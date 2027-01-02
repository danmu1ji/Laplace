// Long search: which search runs next, from where and with which settings, the routes kept, and the checkpoint file.

#include "thread.hpp"
#include "campaign.hpp"
#include "search_internal.hpp"
#include "swift.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace ap::sim {

    namespace {
        constexpr char const* kMagic = "laplace-campaign 1";
        constexpr size_t kMaxRoutes = 16;
        constexpr std::uintmax_t kMaxFileBytes = 256u * 1024u * 1024u;
        constexpr double kUnitsPerSecond = 311.58;  // normal speed, turns x into seconds of level
        constexpr double kWallSeconds = 0.5;        // this much further than the wall counts as past it
        constexpr double kArchiveLead = 2.0;        // the archive hands over to the beam this far past the wall
        constexpr double kMarkSeconds = 0.5;
        constexpr double kBeamSlice = 45.0;
        constexpr double kBeamFirst = 15.0;
        constexpr double kBeamStall = 4.0;          // without progress the first run at a wall ends after this, each next one after twice that
        constexpr double kArchiveSlice = 20.0;
        constexpr double kLeastCost = 5.0;
        constexpr double kArchiveSliceMax = 240.0;
        constexpr double kBriefSlice = 50.0;        // runs of an archive that does not live long, and how many it gets
        constexpr int kBriefRuns = 2;

        struct Hash {
            uint64_t v = 0xcbf29ce484222325ull;
            void bytes(void const* data, size_t size) {
                auto const* p = static_cast<unsigned char const*>(data);
                for (size_t i = 0; i < size; ++i) v = (v ^ p[i]) * 0x100000001b3ull;
            }
            template <class T> void add(T value) {
                static_assert(std::is_arithmetic_v<T>);
                bytes(&value, sizeof value);
            }
            template <class... T> void all(T... values) { (add(values), ...); }
        };

        long long milli(double seconds) { return std::llround(seconds * 1000.0); }

        std::string hex(uint64_t value) {
            char text[17];
            std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(value));
            return text;
        }

        template <class T> bool number(std::string_view text, T& out, int base = 10) {
            auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), out, base);
            return error == std::errc{} && end == text.data() + text.size();
        }

        bool syncFile(std::FILE* file) {
            if (std::fflush(file) != 0) return false;
#ifdef _WIN32
            return _commit(_fileno(file)) == 0;
#else
            return fsync(fileno(file)) == 0;
#endif
        }

        std::FILE* openForWrite(std::filesystem::path const& path) {
#ifdef _WIN32
            return _wfopen(path.c_str(), L"wb");
#else
            return std::fopen(path.c_str(), "wb");
#endif
        }
    }

    uint64_t campaignLevelHash(Game const& start) {
        Hash h;
        World const& w = *start.world;
        // object uids and the exact start position are left out: the game may give new ones each time the level opens
        h.all(w.gdVersion, w.length, w.platformer, w.twoPlayer, w.enable22, w.gridSnapOff, w.startMode, w.startSpeed,
              w.startMini, w.startDual, w.startFlipped, w.startReverse, w.startMirror, w.startFreeMode, w.rotateGameplay,
              w.spawnGroup, w.fixRobotJump, w.decreaseBoostSlide, w.enablePlayerSqueeze, w.fixGravityBug,
              w.enableImpulseFix, w.allowMultiRotation, w.reverseSync, w.sortGroups, w.fixRadiusCollision,
              w.fixNegativeScale, w.allowStaticRotate, std::llround(start.startX), std::llround(start.startY),
              w.objs.size());
        for (Obj const& o : w.objs) {
            h.all(o.id, o.type, o.cls, o.posX, o.posY, o.rot, o.scaleX, o.scaleY, o.width, o.height, o.radius,
                  static_cast<int>(o.flipX), static_cast<int>(o.flipY), static_cast<int>(o.touchTriggered),
                  static_cast<int>(o.spawnTriggered), static_cast<int>(o.multiTriggered));
            for (short group : w.groupsOf(o)) h.add(group);
            if (o.trigIdx >= 0) {
                static_assert(std::is_trivially_copyable_v<ObjTrig> && sizeof(ObjTrig) % 4 == 0 && alignof(ObjTrig) == 4);
                h.bytes(&w.trigOf(o), sizeof(ObjTrig));
            }
        }
        for (ExtProps const& e : w.ext) {
            for (auto const& [key, value] : e.kv) h.all(key, value);
            for (auto const& [key, list] : e.lists) {
                h.add(key);
                for (double value : list) h.add(value);
            }
        }
        for (auto const& remaps : w.spawnRemaps)
            for (auto const& [from, to] : remaps) h.all(from, to);
        // only hashed when present so saved searches of levels without persistent state keep their hash
        if (!w.persistentItems.empty() || !w.persistentTimers.empty()) {
            auto items = w.persistentItems;
            std::sort(items.begin(), items.end());
            h.add(items.size());
            for (auto const& [id, value] : items) h.all(id, value);
            auto timers = w.persistentTimers;
            std::sort(timers.begin(), timers.end());
            h.add(timers.size());
            for (auto const& [id, value] : timers) h.all(id, value == 0.0 ? 0.0 : value);
        }
        return h.v;
    }

    std::filesystem::path campaignFile(std::filesystem::path const& dir, Game const& start, double tps) {
        World const& w = *start.world;
        std::string name = w.levelId > 0 ? std::to_string(w.levelId) : "local-" + hex(campaignLevelHash(start));
        long long const ms = milli(tps > 0 ? tps : w.tps);
        name += "@" + std::to_string(ms / 1000);
        if (ms % 1000) name += "." + std::to_string(1000 + ms % 1000).substr(1);
        return dir / (name + ".campaign");
    }

    bool saveCheckpoint(std::filesystem::path const& file, CampaignCheckpoint const& c, std::string* err) {
        auto fail = [&](std::string why) {
            if (err) *err = std::move(why);
            return false;
        };
        std::string text = kMagic;
        auto line = [&](char const* key, std::string const& value) { text += std::string("\n") + key + " " + value; };
        std::string name = c.levelName;
        std::replace_if(name.begin(), name.end(), [](char ch) { return static_cast<unsigned char>(ch) < 32; }, ' ');
        line("level", std::to_string(c.levelId));
        line("name", name);
        line("tps", hex(std::bit_cast<uint64_t>(c.tps)));
        line("hash", hex(c.levelHash));
        line("completed", c.completed ? "1" : "0");
        line("elapsed-ms", std::to_string(milli(c.elapsed)));
        line("since-progress-ms", std::to_string(milli(c.sinceProgress)));
        line("steps", std::to_string(c.steps));
        line("walls", std::to_string(c.walls));
        line("wall-ms", std::to_string(milli(c.wallDepth)));
        line("by-tick", c.byTick ? "1" : "0");
        for (size_t arm = 0; arm < 2; ++arm)
            line(arm ? "archive" : "beam", std::to_string(c.fails[arm]) + " " + std::to_string(milli(c.spent[arm])) + " " +
                                                   std::to_string(milli(c.passes[arm])));
        for (auto const& route : c.routes) line("route", routeText(route));
        text += "\n";
        Hash sum;
        sum.bytes(text.data(), text.size());
        text += "end " + hex(sum.v) + "\n";

        std::error_code ec;
        if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), ec);
        std::filesystem::path temp = file;
        temp += ".tmp";
        std::FILE* out = openForWrite(temp);
        if (!out) return fail("cannot write the checkpoint");
        bool ok = std::fwrite(text.data(), 1, text.size(), out) == text.size();
        ok = syncFile(out) && ok;
        ok = std::fclose(out) == 0 && ok;
        if (ok) std::filesystem::rename(temp, file, ec);
        if (!ok || ec) {
            std::error_code ignored;
            std::filesystem::remove(temp, ignored);
            return fail(ok ? "cannot replace the checkpoint: " + ec.message() : "cannot write the checkpoint (disk full?)");
        }
        return true;
    }

    CheckpointLoad loadCheckpoint(std::filesystem::path const& file, Game const& start, CampaignCheckpoint& out,
                                  std::string* err) {
        auto fail = [&](CheckpointLoad state, char const* why) {
            if (err) *err = why;
            return state;
        };
        std::error_code ec;
        bool const there = std::filesystem::exists(file, ec);
        if (ec) return fail(CheckpointLoad::Corrupt, "cannot read the checkpoint");
        if (!there) return fail(CheckpointLoad::Missing, "no checkpoint");
        auto const size = std::filesystem::file_size(file, ec);
        if (ec || size > kMaxFileBytes) return fail(CheckpointLoad::Corrupt, "the checkpoint is damaged");
        std::string text(static_cast<size_t>(size), '\0');
        std::ifstream in(file, std::ios::binary);
        if (!in.read(text.data(), static_cast<std::streamsize>(size))) return fail(CheckpointLoad::Corrupt, "cannot read the checkpoint");

        std::string_view const all = text;
        if (all.substr(0, all.find('\n')) != kMagic)
            return fail(CheckpointLoad::Corrupt, "not a checkpoint of this version of the long search");
        size_t const endLine = all.rfind("\nend ");
        uint64_t sum = 0;
        if (endLine == std::string_view::npos || all.size() != endLine + 22 || all.back() != '\n' ||
            !number(all.substr(endLine + 5, 16), sum, 16))
            return fail(CheckpointLoad::Corrupt, "the checkpoint is damaged");
        Hash check;
        check.bytes(all.data(), endLine + 1);
        if (check.v != sum) return fail(CheckpointLoad::Corrupt, "the checkpoint is damaged");

        CampaignCheckpoint c;
        std::vector<std::string_view> routes;
        bool good = true;
        unsigned seen = 0;
        size_t pos = all.find('\n') + 1;
        while (pos < endLine + 1) {
            size_t const stop = all.find('\n', pos);
            std::string_view const row = all.substr(pos, stop - pos);
            pos = stop + 1;
            size_t const space = row.find(' ');
            std::string_view const key = row.substr(0, space);
            std::string_view const value = space == std::string_view::npos ? std::string_view{} : row.substr(space + 1);
            auto time = [&](std::string_view part, double& to) {
                long long ms = 0;
                good = good && number(part, ms) && ms >= 0;
                to = static_cast<double>(ms) / 1000.0;
            };
            if (key == "level") good = good && number(value, c.levelId), seen |= 1;
            else if (key == "name") c.levelName = value;
            else if (key == "tps") {
                uint64_t bits = 0;
                good = good && number(value, bits, 16);
                c.tps = std::bit_cast<double>(bits);
                seen |= 2;
            } else if (key == "hash") good = good && number(value, c.levelHash, 16), seen |= 4;
            else if (key == "completed") c.completed = value == "1";
            else if (key == "elapsed-ms") time(value, c.elapsed);
            else if (key == "since-progress-ms") time(value, c.sinceProgress);
            else if (key == "steps") good = good && number(value, c.steps);
            else if (key == "walls") good = good && number(value, c.walls);
            else if (key == "wall-ms") time(value, c.wallDepth);
            else if (key == "by-tick") c.byTick = value == "1";
            else if (key == "beam" || key == "archive") {
                size_t const arm = key == "archive";
                size_t const a = value.find(' ');
                size_t const b = a == std::string_view::npos ? a : value.find(' ', a + 1);
                if (b == std::string_view::npos) good = false;
                else {
                    good = good && number(value.substr(0, a), c.fails[arm]) && c.fails[arm] >= 0;
                    time(value.substr(a + 1, b - a - 1), c.spent[arm]);
                    time(value.substr(b + 1), c.passes[arm]);
                }
            } else if (key == "route") routes.push_back(value);
        }
        if (!good || seen != 7 || routes.size() > 4 * kMaxRoutes) return fail(CheckpointLoad::Corrupt, "the checkpoint is damaged");
        World const& w = *start.world;
        if (c.levelId != w.levelId) return fail(CheckpointLoad::OtherLevel, "the checkpoint is for another level");
        if (c.tps != w.tps) return fail(CheckpointLoad::OtherLevel, "the checkpoint is for another TPS");
        if (c.levelHash != campaignLevelHash(start))
            return fail(CheckpointLoad::OtherLevel, "the level or its starting state changed since the checkpoint was made");
        for (std::string_view route : routes) {
            c.routes.push_back(parseRoute(route));
            // a full swift table drops swifts without a word: compare instead of replaying a different route
            if (routeText(c.routes.back()) != route) return fail(CheckpointLoad::Corrupt, "a route of the checkpoint cannot be read");
        }
        out = std::move(c);
        return CheckpointLoad::Ok;
    }

    bool setCheckpointAside(std::filesystem::path const& file, std::filesystem::path* movedTo) {
        std::error_code ec;
        if (!std::filesystem::exists(file, ec)) return !ec;
        for (int n = 1; n < 10000; ++n) {
            std::filesystem::path to = file;
            to += ".old" + std::to_string(n);
            if (std::filesystem::exists(to, ec) || ec) continue;
            std::filesystem::rename(file, to, ec);
            if (ec) return false;
            if (movedTo) *movedTo = to;
            return true;
        }
        return false;
    }

    namespace {
        struct Route {
            std::vector<uint8_t> inputs;
            float x = 0.f;
            bool completed = false;
            std::vector<uint32_t> marks;  // coarse player state every kMarkSeconds, to tell routes apart
        };

        class Campaign {
        public:
            Campaign(Game const& start, CampaignOptions const& options, std::atomic<bool> const* cancel)
                : m_start(start), m_opt(options), m_cancel(cancel), m_tps(start.world->tps),
                  m_markTicks(std::max(1, static_cast<int>(std::lround(m_tps * kMarkSeconds)))),
                  m_snapTicks(4 * m_markTicks), m_hash(campaignLevelHash(start)) {
                m_snaps.push_back(start);
                m_routes.push_back(Route{{}, start.p1.x, false, {}});
            }

            CampaignResult run() {
                CampaignResult result;
                if (!open(result)) return result;
                result.started = true;
                result.alreadyComplete = m_routes.front().completed;
                {
                    Watcher const helper(*this);
                    while (!m_routes.front().completed && !stopped()) slice();
                }
                save();
                result.completed = m_routes.front().completed;
                result.inputs = m_routes.front().inputs;
                result.status = status();
                return result;
            }

        private:
            enum Arm : size_t { Beam, Archive };

            Game const& m_start;
            CampaignOptions const& m_opt;
            std::atomic<bool> const* m_cancel;
            double const m_tps;
            int const m_markTicks;
            int m_snapTicks;
            uint64_t const m_hash;
            std::chrono::steady_clock::time_point const m_t0 = std::chrono::steady_clock::now();

            // Shared with the helper thread, under m_mx. Only the campaign thread writes the routes, so it reads them freely.
            std::mutex m_mx;
            std::vector<Route> m_routes;  // never empty, best first
            CampaignCheckpoint m_state;   // counters; its routes are filled when saving
            double m_elapsedBefore = 0;
            double m_progressAt = 0;      // elapsed time of the last progress
            double m_progressDepth = 0;
            double m_rate = 0;
            std::vector<uint8_t> m_runRoute;  // best of the beam run that works, when it is further than the routes
            float m_runX = 0.f;
            bool m_archiveRuns = false;
            std::string m_saveError;

            bool m_wentBack = false;      // some route went back in x: from now on only ticks tell how far a route is
            std::vector<Game> m_snaps;    // states of the best route every m_snapTicks
            std::unique_ptr<ArchiveSearch> m_archive;
            int m_archiveBuild = 0;
            bool m_manyPhases = false;  // several speed change timings open at this wall
            long long m_archiveSteps = 0;  // steps of m_archive already counted
            long long m_sessionSteps = 0;
            std::atomic<bool> m_archiveStop{false};  // cancelled, or past the wall: the beam is faster from there

            double session() const {
                return std::chrono::duration<double>(std::chrono::steady_clock::now() - m_t0).count();
            }
            double left() const { return m_opt.maxSeconds > 0 ? m_opt.maxSeconds - session() : 1e9; }
            bool cancelled() const { return m_cancel && m_cancel->load(); }
            bool stopped() const { return cancelled() || left() <= 0.0 || (m_opt.maxSteps > 0 && stepsLeft() <= 0); }
            // of the session's step budget
            long long stepsLeft() const { return m_opt.maxSteps - m_sessionSteps; }
            // the steps of a run that would take `seconds`, within the budget
            long stepsFor(double seconds) const { return static_cast<long>(std::min(static_cast<long long>(seconds * kStepsPerSecond), stepsLeft())); }
            void say(std::string const& text) const { if (m_opt.log) m_opt.log(text); }

            // how far a route is, in seconds of level
            double depth(Route const& r) const { return r.completed ? 1e9 : depth(r.inputs.size(), r.x); }
            double depth(size_t ticks, float x) const {
                return m_state.byTick ? static_cast<double>(ticks) / m_tps : static_cast<double>(x - m_start.p1.x) / kUnitsPerSecond;
            }

            // under m_mx
            void noteProgress(double d) {
                if (d <= m_progressDepth + 0.1) return;
                m_progressDepth = d;
                m_progressAt = m_elapsedBefore + session();
            }

            // the furthest route of the beam while it runs: shown now, kept when the run ends
            void runReached(std::vector<uint8_t> inputs, float x) {
                double const d = depth(inputs.size(), x);
                if (d <= depth(m_routes.front()) || (!m_runRoute.empty() && d <= depth(m_runRoute.size(), m_runX))) return;
                if (m_opt.onRoute) m_opt.onRoute(inputs);
                std::lock_guard<std::mutex> const lock(m_mx);
                m_runRoute = std::move(inputs);
                m_runX = x;
                noteProgress(d);
            }

            uint32_t mark(Game const& g) const {
                Hash h;
                for (Player const* p : {&g.p1, &g.p2}) {
                    h.all(std::lround(p->y / 4.f), std::lround(p->yVelocity), p->isShip, p->isBall, p->isBird, p->isDart,
                          p->isRobot, p->isSpider, p->isSwing, p->isUpsideDown);
                    if (!g.isDualMode) break;
                }
                return static_cast<uint32_t>(h.v ^ (h.v >> 32));
            }

            size_t sharedWithBest(std::vector<uint8_t> const& inputs) const {
                auto const& best = m_routes.front().inputs;
                size_t const n = std::min(best.size(), inputs.size());
                return static_cast<size_t>(std::mismatch(inputs.begin(), inputs.begin() + static_cast<long>(n), best.begin()).first - inputs.begin());
            }

            // state after the first `ticks` inputs, from the nearest stored state of the best route
            Game stateAt(std::vector<uint8_t> const& inputs, size_t ticks) const {
                size_t const same = std::min(ticks, sharedWithBest(inputs));
                size_t const snap = std::min(same / static_cast<size_t>(m_snapTicks), m_snaps.size() - 1);
                Game g = m_snaps[snap];
                for (size_t t = snap * static_cast<size_t>(m_snapTicks); t < ticks && !cancelled(); ++t) stepTick(g, inputs[t]);
                return g;
            }

            // Replays a route and cuts it at its death or at the end of the level; nothing if cancelled, unless `always`: the
            // result of a run must be kept even when it was stopped.
            std::optional<Route> measure(std::vector<uint8_t> const& inputs, bool always = false, bool fromStart = false) {
                size_t const same = fromStart ? 0 : sharedWithBest(inputs);
                size_t const snap = std::min(same / static_cast<size_t>(m_snapTicks), m_snaps.size() - 1);
                size_t t = snap * static_cast<size_t>(m_snapTicks);
                Game g = m_snaps[snap];
                Route r;
                auto const& known = m_routes.front().marks;
                r.marks.assign(known.begin(), known.begin() + static_cast<long>(std::min(known.size(), t / static_cast<size_t>(m_markTicks))));
                float maxX = g.p1.x;
                r.x = g.p1.x;
                while (t < inputs.size() && !g.completed) {
                    if (!always && (t & 1023) == 0 && cancelled()) return std::nullopt;
                    stepTick(g, inputs[t]);
                    if (g.died) break;
                    ++t;
                    r.x = g.p1.x;
                    maxX = std::max(maxX, r.x);
                    if (r.x < maxX - 90.f) m_wentBack = true;
                    if (t % static_cast<size_t>(m_markTicks) == 0) r.marks.push_back(mark(g));
                }
                r.inputs.assign(inputs.begin(), inputs.begin() + static_cast<long>(t));
                r.completed = g.completed && !g.died;
                return r;
            }

            // true if the two routes were in different states at two marks or more in the last 20 s before the shorter one ends
            static bool differ(Route const& a, Route const& b) {
                size_t const n = std::min(a.marks.size(), b.marks.size());
                int count = 0;
                for (size_t i = n > 40 ? n - 40 : 0; i < n; ++i) count += a.marks[i] != b.marks[i];
                return count >= 2;
            }

            // keeps the furthest route, then the furthest ones that differ from those already kept
            void keep(std::vector<Route> found) {
                if (found.empty()) return;
                if (m_wentBack && !m_state.byTick) {
                    std::lock_guard<std::mutex> const lock(m_mx);
                    m_state.byTick = true;
                    m_progressDepth = depth(m_routes.front());
                    if (m_state.wallDepth > 0) m_state.wallDepth = m_progressDepth;
                }
                std::vector<Route> all = m_routes;
                size_t const oldBest = all.front().inputs.size();
                std::move(found.begin(), found.end(), std::back_inserter(all));
                std::stable_sort(all.begin(), all.end(), [this](Route const& a, Route const& b) { return depth(a) > depth(b); });
                std::vector<Route> kept;
                for (Route& r : all) {
                    if (kept.size() >= kMaxRoutes) break;
                    if (std::all_of(kept.begin(), kept.end(), [&](Route const& k) { return differ(k, r); })) kept.push_back(std::move(r));
                }
                size_t const same = sharedWithBest(kept.front().inputs);
                bool const newBest = same < kept.front().inputs.size() || same < oldBest;
                {
                    std::lock_guard<std::mutex> const lock(m_mx);
                    m_routes = std::move(kept);
                    noteProgress(depth(m_routes.front()));
                }
                if (newBest && m_opt.onRoute) m_opt.onRoute(m_routes.front().inputs);
                if (newBest) rebuildSnaps(same);
            }

            // stores the states of the best route again from its first new tick
            void rebuildSnaps(size_t same) {
                auto const& best = m_routes.front().inputs;
                m_snaps.resize(std::min(m_snaps.size(), same / static_cast<size_t>(m_snapTicks) + 1), m_start);
                Game g = m_snaps.back();
                for (size_t t = (m_snaps.size() - 1) * static_cast<size_t>(m_snapTicks); t < best.size() && !cancelled();) {
                    stepTick(g, best[t]);
                    if (++t % static_cast<size_t>(m_snapTicks) != 0) continue;
                    m_snaps.push_back(g);
                    if (m_snaps.size() < 160) continue;
                    size_t n = 0;
                    for (size_t i = 0; i < m_snaps.size(); i += 2, ++n)
                        if (i != n) m_snaps[n] = std::move(m_snaps[i]);
                    m_snaps.resize(n, m_start);
                    m_snapTicks *= 2;
                    t = (n - 1) * static_cast<size_t>(m_snapTicks);
                    g = m_snaps.back();
                }
            }

            // sets up the checkpoint file, loads it on resume; false: refused
            bool open(CampaignResult& result) {
                m_state.levelId = m_start.world->levelId;
                m_state.levelName = m_start.world->levelName;
                m_state.tps = m_tps;
                m_state.levelHash = m_hash;
                if (m_opt.file.empty()) return true;
                if (!m_opt.resume) {
                    std::filesystem::path moved;
                    if (!setCheckpointAside(m_opt.file, &moved)) {
                        result.error = "an older checkpoint is in the way and cannot be renamed";
                        return false;
                    }
                    if (!moved.empty()) say("older checkpoint kept as " + moved.filename().string());
                    return true;
                }
                CampaignCheckpoint saved;
                result.load = loadCheckpoint(m_opt.file, m_start, saved, &result.error);
                if (result.load == CheckpointLoad::Missing) {
                    result.error.clear();
                    return true;
                }
                if (result.load != CheckpointLoad::Ok) return false;
                std::vector<Route> routes;
                // the rules may have become stricter since: only the part within them is used
                SwiftRules const rules(m_opt.swift, m_tps, m_opt.beam.maxCps, m_opt.beam.maxRate);
                for (auto const& inputs : saved.routes) {
                    size_t ok = ticksWithinRules(inputs, rules, 0, true);
                    if (m_opt.beam.antiSecretWay) ok = std::min(ok, search_impl::ticksWithPortals(m_start, inputs, false));
                    auto r = measure({inputs.begin(), inputs.begin() + static_cast<long>(ok)});
                    if (!r) {
                        result.error = "stopped while loading";
                        return false;
                    }
                    routes.push_back(std::move(*r));
                }
                bool const whole = saved.routes.empty() || (routes.front().inputs.size() == saved.routes.front().size() &&
                                                            routes.front().completed == saved.completed);
                if (!whole) {
                    // another simulator version or start state, or stricter rules: go on with what still replays, but keep the file
                    std::filesystem::path moved;
                    if (!setCheckpointAside(m_opt.file, &moved)) {
                        result.error = "the saved route no longer replays and its checkpoint cannot be renamed";
                        return false;
                    }
                    say("the saved route can only be used up to tick " + std::to_string(routes.front().inputs.size()) + " of " +
                        std::to_string(saved.routes.front().size()) + "; old checkpoint kept as " + moved.filename().string());
                }
                saved.routes.clear();
                m_state = std::move(saved);
                m_wentBack = m_state.byTick;
                m_elapsedBefore = m_state.elapsed;
                keep(std::move(routes));
                m_progressAt = std::max(0.0, m_elapsedBefore - m_state.sinceProgress);
                if (!whole) m_state.wallDepth = depth(m_routes.front());
                result.resumed = true;
                return true;
            }

            // --- one run of a search

            void slice() {
                // Budget rule: at a wall, time is shared by how many walls each search passed lately. The beam starts.
                auto const share = [this](Arm a) { return m_state.spent[a] / (1.0 + m_state.passes[a]); };
                Arm const arm = share(Beam) <= share(Archive) ? Beam : Archive;
                {
                    std::lock_guard<std::mutex> const lock(m_mx);
                    m_archiveRuns = arm == Archive;
                }
                double const from = session();
                long long const steps = arm == Beam ? beamSlice() : archiveSlice();
                // with a step budget the runs are charged by their steps, not by the clock
                double const seconds = std::max(1e-3, m_opt.maxSteps > 0 ? static_cast<double>(steps) / kStepsPerSecond : session() - from);
                m_sessionSteps += steps;

                std::lock_guard<std::mutex> const lock(m_mx);
                m_state.steps += steps;
                m_rate = static_cast<double>(steps) / seconds;
                // a run that ends at once must not win every turn
                m_state.spent[arm] += std::max(seconds, kLeastCost);
                if (double const d = depth(m_routes.front()); d > m_state.wallDepth + kWallSeconds) {
                    // the first stretch from the start is no wall
                    if (m_state.wallDepth > 0) ++m_state.walls;
                    for (double& p : m_state.passes) p *= 0.8;
                    m_state.passes[arm] += 1.0;
                    m_state.wallDepth = d;
                    m_state.spent = {};
                    m_state.fails = {};
                } else if (!stopped()) {
                    ++m_state.fails[arm];
                }
            }

            // Beam from a state before the wall. Each failure backs up twice as far; once it has been back to the start, the
            // round begins again with a wider beam. Settings and the route it starts from change each time.
            long long beamSlice() {
                int const n = m_state.fails[Beam];
                size_t const pick = static_cast<size_t>(n) % std::min(m_routes.size(), static_cast<size_t>(1 + n / 2));
                Route const& route = m_routes[pick];
                double const length = static_cast<double>(route.inputs.size()) / m_tps;
                int const round = 2 + static_cast<int>(std::ceil(std::log2(std::max(1.0, length))));
                double const back = 0.5 * std::exp2(n % round);
                size_t const ticks = back >= length ? 0 : static_cast<size_t>((length - back) * m_tps);
                std::vector<uint8_t> inputs(route.inputs.begin(), route.inputs.begin() + static_cast<long>(ticks));
                Game const from = stateAt(inputs, ticks);
                if (cancelled()) return 0;

                SearchOptions o = m_opt.beam;
                o.tps = m_tps;
                o.threads = m_opt.threads;
                o.threadInit = m_opt.threadInit;
                o.archive = false;  // the campaign runs its own
                o.swift = m_opt.swift;
                o.priorInputs = inputs;
                // a short first run, so that there is soon something to show and to save
                o.timeLimit = std::max(0.1, std::min(m_routes.front().inputs.empty() && n == 0 ? kBeamFirst : kBeamSlice, left()));
                if (kBeamStall * std::exp2(n) < kBeamSlice) o.stallSeconds = kBeamStall * std::exp2(n);
                if (m_opt.maxSteps > 0) {
                    o.maxSteps = std::max(1L, stepsFor(m_routes.front().inputs.empty() && n == 0 ? kBeamFirst : kBeamSlice));
                    o.timeLimit = o.stallSeconds = 0;
                }
                o.beamWidth = m_opt.beam.beamWidth << std::min(n / round, 3);
                int const roomFor = static_cast<int>(std::min<size_t>(m_opt.memoryMb * 8, 1 << 20));
                o.maxBeamWidth = std::max(o.beamWidth, std::min(std::max(o.beamWidth * 16, 6400), roomFor));
                o.maxTicks = static_cast<long>(std::min<size_t>(m_opt.memoryMb * (1u << 17), 2'000'000'000u));
                float const finer = n % 3 == 0 ? 1.f : n % 3 == 1 ? 0.5f : 0.25f;
                o.quantY *= finer;
                o.quantV *= finer;
                o.tieSalt = n == 0 ? 0 : m_opt.seed * 1000003u + static_cast<uint64_t>(m_state.walls) * 1009u + static_cast<uint64_t>(n);
                if (n % 4 == 2) o.pressCost = 0;
                if (n % 4 == 3) o.minPressGap = std::max(1, o.minPressGap / 4);
                o.onRoute = [&](std::vector<uint8_t> const& tail, float x) {
                    std::vector<uint8_t> whole = inputs;
                    whole.insert(whole.end(), tail.begin(), tail.end());
                    runReached(std::move(whole), x);
                };
                SearchResult const found = searchPath(from, o, m_cancel);
                inputs.insert(inputs.end(), found.inputs.begin(), found.inputs.end());
                if (auto r = measure(inputs, true)) {
                    // the run may have ended on a route that is not its furthest
                    if (!m_runRoute.empty() && depth(m_runRoute.size(), m_runX) > depth(*r))
                        if (auto shown = measure(m_runRoute, true); shown && depth(*shown) > depth(*r)) r = std::move(shown);
                    bool const further = depth(*r) > depth(m_routes.front());
                    add({std::move(*r)});
                    {
                        std::lock_guard<std::mutex> const lock(m_mx);
                        m_runRoute.clear();
                    }
                    if (further && m_archive && !cancelled()) m_archive->addRoute(m_routes.front().inputs);
                }
                return found.stats.ticksSimulated;
            }

            // The tick one second before the route meets its speed change `count` from the end. In auto scroll that one fixes
            // where the ticks fall on all that follows: a gap that no tick falls into can only be passed by going back to it.
            size_t beforeSpeedChange(std::vector<uint8_t> const& inputs, int count) const {
                std::vector<size_t> changes;
                Game g = m_start;
                float speed = g.p1.playerSpeed;
                for (size_t t = 0; t < inputs.size() && !g.died; ++t) {
                    stepTick(g, inputs[t]);
                    if (std::exchange(speed, g.p1.playerSpeed) != g.p1.playerSpeed) changes.push_back(t);
                }
                if (changes.size() < static_cast<size_t>(count)) return 0;
                size_t const at = changes[changes.size() - static_cast<size_t>(count)];
                return at - std::min(at, static_cast<size_t>(m_tps));
            }

            // Which archive works after n failed runs at a wall, and for how long. Its luck differs a lot from one to the next:
            // most walls fall within a minute or two to a new one that starts a little before them, or not for hours to an old
            // one. So after the first there are mostly short-lived ones, and a long one every fourth time.
            struct Turn {
                int build = 0;
                double seconds = 0;
                bool brief = false;
            };
            static Turn archiveTurn(int n, bool manyPhases) {
                if (n < 3) return {0, kArchiveSlice * std::exp2(n), false};
                n -= 3;
                int const longRuns = manyPhases ? 6 : 3;
                int const round = 3 * kBriefRuns + longRuns;
                int const at = n % round;
                int const first = 1 + n / round * 4;
                if (at < 3 * kBriefRuns) return {first + at / kBriefRuns, kBriefSlice, true};
                return {first + 3, kArchiveSliceMax, false};
            }

            // The archive keeps its states between runs. When a wall outlasts its turn it is built again: with a new seed, from
            // routes cut further back or to before a speed change, and the long ones with swifts the other way or from nothing.
            long long archiveSlice() {
                int const n = m_state.fails[Archive];
                if (n == 0) m_archiveBuild = 0;  // the one that passed the last wall, if there is one
                if (n <= 3) m_manyPhases = m_archive && m_archive->openPhases().size() > 1;
                Turn const turn = archiveTurn(n, m_manyPhases);
                int const build = turn.build;
                int const longOnes = turn.brief ? 0 : build / 4;
                if (!m_archive || build != m_archiveBuild) {
                    m_archive.reset();
                    m_archiveSteps = 0;
                    ArchiveOptions o;
                    o.tps = m_tps;
                    o.threads = m_opt.threads;
                    o.memoryMb = std::max<size_t>(64, m_opt.memoryMb * 6 / 10);
                    o.seed = m_opt.seed + static_cast<uint64_t>(m_state.walls) * 101u + static_cast<uint64_t>(build);
                    o.swift = m_opt.swift;
                    if (longOnes % 3 == 1) o.swift.on = false;
                    o.maxCps = m_opt.beam.maxCps;
                    o.antiSecretWay = m_opt.beam.antiSecretWay;
                    o.soloPortals = build == 0;
                    o.maxRate = m_opt.beam.maxRate;
                    o.threadInit = m_opt.threadInit;
                    m_archive = std::make_unique<ArchiveSearch>(m_start, o);
                    if (longOnes == 0 || longOnes % 3 != 2)
                        for (Route const& r : m_routes) {
                            if (stopped()) return 0;
                            size_t cut = 0;
                            int const at = (build - 1) % 4;
                            int const round = (build - 1) / 4;
                            if (longOnes > 0) cut = static_cast<size_t>(4.0 * std::exp2(std::min(4 + longOnes, 10)) * m_tps);
                            else if (build > 0 && at == 1) cut = r.inputs.size() - beforeSpeedChange(r.inputs, 1 + round % 4);
                            else if (build > 0) cut = static_cast<size_t>(4.0 * std::exp2(std::min(at + round, 12)) * m_tps);
                            m_archive->addRoute({r.inputs.begin(), r.inputs.end() - static_cast<long>(std::min(cut, r.inputs.size()))});
                        }
                }
                m_archiveBuild = build;
                double const seconds = std::max(0.1, std::min(turn.seconds, left()));

                // the furthest route is kept while it runs, so that a crash can't lose a long run
                std::mutex callback;
                double last = session();
                m_archiveStop = cancelled();
                bool const counted = m_opt.maxSteps > 0;
                ArchiveResult const found = m_archive->run(counted ? 0.0 : seconds, &m_archiveStop, [&](ArchiveResult const& r) {
                    std::lock_guard<std::mutex> const lock(callback);
                    if (r.inputs.empty() || session() - last < 1.0) return;
                    if (auto route = measure(r.inputs); route && depth(*route) > depth(m_routes.front())) add({std::move(*route)});
                    if (!counted && depth(m_routes.front()) > m_state.wallDepth + kArchiveLead) m_archiveStop = true;
                    last = session();
                }, 0, counted ? std::max(1L, stepsFor(turn.seconds)) : 0);
                std::vector<Route> routes;
                if (auto r = measure(found.inputs, true)) routes.push_back(std::move(*r));
                add(std::move(routes));
                if (!m_routes.front().completed) {
                    for (auto const& inputs : m_archive->routes(kMaxRoutes))
                        if (auto r = measure(inputs)) routes.push_back(std::move(*r));
                    add(std::move(routes));
                }
                // counted by the archive since it was made
                return found.steps - std::exchange(m_archiveSteps, found.steps);
            }

            // keeps routes; one that completes must also complete when replayed from the very start
            void add(std::vector<Route> routes) {
                for (Route& r : routes)
                    if (r.completed) {
                        auto whole = measure(r.inputs, true, true);
                        if (!whole->completed) say("a complete route failed its replay from the start");
                        r = std::move(*whole);
                    }
                keep(std::move(routes));
            }

            // --- helper thread

            CampaignStatus status() {
                std::lock_guard<std::mutex> const lock(m_mx);
                CampaignStatus s;
                Route const& best = m_routes.front();
                s.elapsed = m_elapsedBefore + session();
                s.sinceProgress = std::max(0.0, s.elapsed - m_progressAt);
                float const length = m_start.world->length;
                bool const run = !m_runRoute.empty() && depth(m_runRoute.size(), m_runX) > depth(best);
                s.tick = static_cast<int>(run ? m_runRoute.size() : best.inputs.size());
                s.x = run ? m_runX : best.x;
                s.percent = best.completed ? 100.0 : length > 0.f ? std::clamp(100.0 * s.x / length, 0.0, 99.99) : 0.0;
                s.walls = m_state.walls;
                s.routes = static_cast<int>(m_routes.size());
                s.steps = m_state.steps;
                s.stepsPerSecond = m_rate;
                s.archive = m_archiveRuns;
                s.saveError = m_saveError;
                return s;
            }

            void save() {
                if (m_opt.file.empty()) return;
                CampaignCheckpoint c;
                {
                    std::lock_guard<std::mutex> const lock(m_mx);
                    c = m_state;
                    c.completed = m_routes.front().completed;
                    c.elapsed = m_elapsedBefore + session();
                    c.sinceProgress = std::max(0.0, c.elapsed - m_progressAt);
                    for (Route const& r : m_routes) c.routes.push_back(r.inputs);
                }
                std::string error;
                if (!saveCheckpoint(m_opt.file, c, &error)) say(error);
                std::lock_guard<std::mutex> const lock(m_mx);
                m_saveError = std::move(error);
            }

            // reports the progress and writes the checkpoints, until stop is set
            void watch(std::mutex& mx, std::condition_variable& wake, bool const& stop) {
                if (m_opt.threadInit) m_opt.threadInit();
                double saved = session();
                double told = saved;
                std::unique_lock<std::mutex> lock(mx);
                while (!wake.wait_for(lock, std::chrono::milliseconds(100), [&] { return stop; })) {
                    lock.unlock();
                    if (cancelled()) m_archiveStop = true;
                    if (session() - told >= 1.0) {
                        told += 1.0;
                        if (m_opt.progress) m_opt.progress(status());
                        if (session() - saved >= m_opt.saveSeconds) {
                            save();
                            saved = session();
                        }
                    }
                    lock.lock();
                }
            }

            // runs watch on its own thread while it lives (std::jthread is missing in the NDK's and Apple's libc++)
            class Watcher {
            public:
                explicit Watcher(Campaign& campaign) : m_thread([this, &campaign] { campaign.watch(m_mx, m_wake, m_stop); }) {}
                ~Watcher() {
                    {
                        std::lock_guard<std::mutex> const lock(m_mx);
                        m_stop = true;
                    }
                    m_wake.notify_all();
                    m_thread.join();
                }
                Watcher(Watcher const&) = delete;
                Watcher& operator=(Watcher const&) = delete;

            private:
                std::mutex m_mx;
                std::condition_variable m_wake;
                bool m_stop = false;
                Thread m_thread;
            };
        };
    }

    CampaignResult runCampaign(Game const& start, CampaignOptions const& options, std::atomic<bool> const* cancel) {
        return Campaign(start, options, cancel).run();
    }

}
