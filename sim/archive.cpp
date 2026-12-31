// Archive search: floods from stored states without costs or kill rules. Every thread runs its own floods, they share the
// archive: a few states every 0.25 s of the level with the inputs that lead there.

#include "archive.hpp"
#include "search_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_set>

namespace ap::sim {
    using namespace search_impl;

    namespace {
        using Clock = std::chrono::steady_clock;

        constexpr double kLayerSeconds = 0.25;
        constexpr size_t kLayerRoom = 48;       // states kept in a layer
        constexpr size_t kLayerAdds = 24;       // states one flood adds to a layer
        constexpr size_t kCaps[] = {300, 1000, 3000};
        constexpr int kAwayStride = 8;          // ticks between two checks that the player is still in the level
        constexpr double kAwaySeconds = 0.5;    // outside for that long: dropped when other states are inside
        constexpr double kAwayMaxSeconds = 5.0;
        constexpr float kAwayReach = 300.f;
        constexpr float kBackJump = 6000.f;     // a teleport this far back loops
        constexpr int kMaxShift = 20;
        constexpr int kMaxPresses = 3;

        double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

        uint64_t mix(uint64_t a, uint64_t b) { return KeyHash::splitmix(a ^ KeyHash::splitmix(b)); }

        template <class T>
        uint64_t bitsOf(T v) {
            uint64_t u = 0;
            std::memcpy(&u, &v, sizeof v);
            return u;
        }

        // inputs from a stored state to the next one, the chain of `up` leads back to the start
        struct Seg {
            std::shared_ptr<Seg> up;
            std::vector<uint8_t> acts;

            Seg(std::shared_ptr<Seg> parent, std::vector<uint8_t> inputs) : up(std::move(parent)), acts(std::move(inputs)) {}
            Seg(Seg const&) = delete;
            Seg& operator=(Seg const&) = delete;
            // frees a long chain without recursion
            ~Seg() {
                for (std::shared_ptr<Seg> s = std::move(up); s && s.use_count() == 1;) s = std::exchange(s->up, nullptr);
            }
        };
        using SegPtr = std::shared_ptr<Seg>;

        std::vector<uint8_t> inputsOf(Seg const* seg) {
            std::vector<Seg const*> chain;
            for (; seg; seg = seg->up.get()) chain.push_back(seg);
            std::vector<uint8_t> out;
            for (size_t i = chain.size(); i-- > 0;) out.insert(out.end(), chain[i]->acts.begin(), chain[i]->acts.end());
            return out;
        }

        // the state without the position and speed of the players, and these
        struct Cell {
            uint64_t base = 0;
            float x = 0.f;
            float y = 0.f;
            float v = 0.f;
            float y2 = 0.f;
            float v2 = 0.f;

            // cell of the grid with steps of 0.001 * 2^shift
            uint64_t at(int shift) const {
                float const q = 0.001f * static_cast<float>(1 << shift);
                auto step = [](float value, float size) {
                    return static_cast<uint64_t>(static_cast<int64_t>(std::floor(value / size)));
                };
                uint64_t h = mix(base, step(y, q));
                h = mix(h, step(v, q * 0.25f));
                h = mix(h, step(x, std::max(q, 0.01f)));
                if (y2 != 0.f || v2 != 0.f) h = mix(mix(h, step(y2, q)), step(v2, q * 0.25f));
                return h;
            }
        };

        Cell cellOf(Game const& g) {
            Key const k = makeKey(g, 1e9f, 1e9f);
            Cell c{mix(k.flags, k.extra), g.p1.x, g.p1.y, static_cast<float>(g.p1.yVelocity)};
            if (g.isDualMode) {
                c.y2 = g.p2.y;
                c.v2 = static_cast<float>(g.p2.yVelocity);
            }
            return c;
        }

        // nearly every field that decides what happens next, so only states with the same future are merged
        uint64_t exactKey(Game const& g, Cell const& cell) {
            uint64_t h = cell.base;
            if (g.trig.on) h = mix(h, computeTrigSig(g));
            for (Player const* p : {&g.p1, &g.p2}) {
                if (p->wasOnSlope || p->isOnSlope) h = mix(h, bitsOf(p->totalTime - p->slopeStartTime));
                h = mix(h, (p->isOnGround4 ? 1u : 0u) | (p->wasRobotJump ? 2u : 0u) | (p->wasJumpBuffered ? 4u : 0u));
                h = mix(h, bitsOf(p->x) ^ (bitsOf(p->y) << 32));
                h = mix(h, bitsOf(p->yVelocity));
                h = mix(h, bitsOf(p->fallStartY));
                h = mix(h, bitsOf(p->accelerationOrSpeed));
                h = mix(h, bitsOf(p->slopeVelocity));
                h = mix(h, static_cast<uint64_t>(p->currentSlope));
                if (p->isDashing) h = mix(h, bitsOf(p->dashY));
                if (!p->isBall && !p->isRobot && !p->isSpider) h = mix(h, bitsOf(p->rotation));
                uint64_t rings = 0;
                for (int r : p->touchingRings) rings += KeyHash::splitmix(static_cast<uint64_t>(r));
                h = mix(h, rings);
                if (!g.isDualMode) break;
            }
            return h;
        }

        // rough size of a state, the shared parts are split between their owners
        size_t bytesOf(Game const& g) {
            auto size = [](auto const& v) { return v.capacity() * sizeof(v[0]); };
            size_t n = sizeof(Game) + size(g.objState.items) + size(g.triggeredIDs.items) + size(g.activatedObjectIDs.items) +
                       size(g.trig.yHist) + size(g.trig.afRing) + size(g.trig.afRingH) + size(g.trig.collided.items);
            if (!g.trig.on) return n;
            if (g.trig.h) {
                TrigHeavy const& h = *g.trig.h;
                size_t shared = sizeof(TrigHeavy) + size(h.offBits) + size(h.spawnQueue) + size(h.counts) + size(h.collisions) +
                                size(h.actBits) + size(h.items.items) + size(h.timers) + size(h.seqs.items);
                TrigMotion const& m = h.M();
                shared += (sizeof(TrigMotion) + size(m.groupOff.items) + size(m.cmds) + size(m.cellOv.items) * 4 + size(m.movedGroups)) /
                          static_cast<size_t>(std::max<long>(1, static_cast<long>(h.mo.use_count())));
                n += shared / static_cast<size_t>(std::max<long>(1, static_cast<long>(g.trig.h.use_count())));
            }
            if (g.trig.d)
                n += (sizeof(TrigDyn) + g.trig.d->objDyn.size() * (sizeof(ObjDyn) + 8)) /
                     static_cast<size_t>(std::max<long>(1, static_cast<long>(g.trig.d.use_count())));
            if (g.trig.areaOffP)
                n += size(g.trig.areaOffP->items) / static_cast<size_t>(std::max<long>(1, g.trig.areaOffP.use_count()));
            return n;
        }

        // Is a player on an orb that fires again on every tick with a new press? One swift a tick is then worth as much as
        // the first, so the token bucket does not count them.
        bool onMultiOrb(Game const& g, int player) {
            auto touches = [&](Player const& p) {
                return std::any_of(p.touchingRings.begin(), p.touchingRings.end(),
                                   [&](int uid) {
                                       int const i = g.world->indexOfUid(uid);
                                       return i >= 0 && g.world->objs[static_cast<size_t>(i)].multiActivate;
                                   });
            };
            if (g.isDualMode && !g.twoPlayerMode) return touches(g.p1) || touches(g.p2);
            return touches(player ? g.p2 : g.p1);
        }

        // Swifts worth trying, per player: they alternate and start opposite to the held state.
        class ArchiveSwifts {
        public:
            explicit ArchiveSwifts(SwiftLimits const& limits) : m_max(limits.on ? std::min(limits.maxPressesPerTick, kMaxPresses) : 0) {
                for (int player = 0; player < 2; ++player)
                    for (bool held : {false, true}) {
                        std::string seq;
                        for (int k = 0; k < kMaxPresses * 2 + 1; ++k) {
                            seq += ((k & 1) == 0) != held ? 'h' : 'r';
                            // the longest one starting held ends with a release after the last press
                            if (seq.size() < 2 || presses(held, k) > m_max) continue;
                            m_codes[player][held][static_cast<size_t>(k)] = player ? swiftCode("", seq) : swiftCode(seq, "");
                        }
                    }
            }

            bool on() const { return m_max > 0; }

            // calls add(buttons) for each swift of a player; bit is the player's button, other the button of the other one
            template <class F>
            void offer(Game const& g, int player, bool held, bool both, bool clicksCount, bool multiOrb, uint8_t other, F&& add) const {
                int targets = 0;
                bool dash = false;
                bool flap = false;
                auto look = [&](Player const& p) {
                    bool const flies = p.isShip || p.isDart || p.isBird || p.isSwing;
                    targets += static_cast<int>(p.touchingRings.size()) + (p.isOnGround && !flies ? 1 : 0);
                    dash = dash || p.isDashing;
                    flap = flap || p.isBird || p.isSwing;
                };
                if (both || player == 0) look(g.p1);
                if (both || player == 1) look(g.p2);
                if (multiOrb) targets = std::max(targets, 2);
                int const most = std::clamp(targets, 1, m_max);
                uint8_t const bit = static_cast<uint8_t>(1u << player);
                auto put = [&](int k) {
                    uint8_t const code = m_codes[player][held][static_cast<size_t>(k)];
                    bool const endsHeld = ((k & 1) == 0) != held;
                    if (code) add(static_cast<uint8_t>(code | other | (endsHeld ? bit : 0)));
                };
                if (!held) {
                    if (targets == 0 && !clicksCount) return;
                    for (int k = 1; presses(false, k) <= most && k < kMaxPresses * 2; ++k) put(k);
                } else {
                    if (targets == 0 && !dash && !flap && !clicksCount) return;
                    put(1);
                    if (targets == 0 && !dash) return;
                    for (int k = 2; presses(true, k) <= most && k <= kMaxPresses * 2; ++k) put(k);
                }
            }

        private:
            // presses among the first k + 1 events
            static int presses(bool held, int k) { return held ? (k + 1) / 2 : k / 2 + 1; }

            int m_max;
            uint8_t m_codes[2][2][kMaxPresses * 2 + 1] = {};
        };

        struct State {
            Game g;
            std::array<float, 2> tokens{};
            int away = 0;  // ticks outside the level
        };

        struct Stored {
            State node;
            SegPtr seg;
            uint64_t key = 0;
            size_t bytes = 0;
        };

        struct Step {
            uint32_t parent;
            uint8_t act;
        };

        // one flood of a thread, kept between runs. Slots of cur and next are reused to spare allocations.
        struct Flood {
            bool active = false;
            int tick = 0;      // ticks since the start state
            size_t cap = 0;
            bool swifts = false;
            std::vector<State> cur;
            std::vector<State> next;
            size_t nCur = 0;
            size_t nNext = 0;
            size_t parent = 0;  // next state to expand
            bool anyInside = false;
            std::vector<SegPtr> base;             // path to each state of the last layer passed
            std::vector<std::vector<Step>> hist;  // steps since then
            std::vector<Step> steps;
            std::vector<Cell> cells;
            CountTable seen;

            // which base state cur[i] comes from, and its inputs since
            std::pair<SegPtr, std::vector<uint8_t>> pathTo(size_t i) const {
                std::vector<uint8_t> acts(hist.size());
                for (size_t t = hist.size(); t-- > 0;) {
                    acts[t] = hist[t][i].act;
                    i = hist[t][i].parent;
                }
                return {base[i], std::move(acts)};
            }
        };
    }

    struct ArchiveSearch::Impl {
        struct Worker {
            uint64_t rng = 0;
            int back = 1;  // how many layers before the wall it may restart
            int seenBest = 0;
            Flood flood;
            CountTable cellCount;
            std::vector<size_t> order;
            TrigLocalCtx local;

            uint64_t random() { return KeyHash::splitmix(rng++); }
        };

        ArchiveOptions opt;
        Game start;
        double tps = 240.0;
        int layerTicks = 60;
        int awayTicks = 120;
        int awayMaxTicks = 1200;
        float tokensPerTick = 0.f;
        bool checkMenus = false;
        float endZoneX = std::numeric_limits<float>::infinity();
        LevelPresence presence;
        ArchiveSwifts swifts;
        std::vector<Worker> workers;

        mutable std::mutex mx;
        std::vector<std::vector<Stored>> layers;
        size_t storedBytes = 0;
        // furthest route, `won` when it completes the level
        SegPtr bestSeg;
        std::vector<uint8_t> bestTail;
        std::atomic<int> bestTick{0};
        bool won = false;
        ArchiveResult verified;

        std::atomic<bool> stop{false};
        std::atomic<bool> improved{false};
        std::atomic<long long> steps{0};

        Impl(Game const& from, ArchiveOptions const& options) : opt(options), start(from), swifts(options.swift) {
            World const* const world = start.world;
            tps = opt.tps == 240.0 && world && world->tps != 240.0 ? world->tps : opt.tps;
            if (!(tps > 0.0) || !std::isfinite(tps)) tps = 240.0;
            auto ticks = [&](double seconds) { return std::max(4, static_cast<int>(std::lround(tps * seconds))); };
            layerTicks = ticks(kLayerSeconds);
            awayTicks = ticks(kAwaySeconds);
            awayMaxTicks = ticks(kAwayMaxSeconds);
            tokensPerTick = static_cast<float>(std::max(0.0, opt.swift.perSecond) / tps);
            if (world && !world->platformer) {
                checkMenus = !world->menus.empty() || !world->ldmTouch.empty();
                presence.build(*world);
                float const endX = endActivationX(*world);
                endZoneX = (std::isfinite(endX) ? endX : world->length - 300.f) - 900.f;
            }
            workers.resize(static_cast<size_t>(std::max(1, opt.threads)));
            for (size_t i = 0; i < workers.size(); ++i) workers[i].rng = mix(opt.seed, i);
            State root;
            root.g = start;
            root.tokens.fill(static_cast<float>(opt.swift.burst));
            layers.resize(1);
            store(0, root, nullptr);
            verified.x = start.p1.x;
            verified.tick = start.tick;
        }

        bool stopping() const { return stop.load(std::memory_order_relaxed); }

        // token bucket after a tick; `free`: the players whose swifts did not count
        void refill(State& n, uint8_t act, std::array<bool, 2> free) const {
            SwiftSeq const* const s = swiftOf(act);
            for (size_t p = 0; p < 2; ++p) {
                bool const used = s && !free[p] && !(p ? s->p2 : s->p1).empty();
                n.tokens[p] = std::max(0.f, std::min(static_cast<float>(opt.swift.burst), n.tokens[p] + tokensPerTick) - (used ? 1.f : 0.f));
            }
        }

        // counts the ticks a state spent away from every gameplay object
        int awayAfter(Game const& g, int away) const {
            if (!presence.ok() || g.isPlatformer || g.p1.x >= endZoneX) return 0;
            bool const in = presence.any(g, g.p1.x, g.p1.y, kAwayReach, kAwayReach) != 0 &&
                            (!g.isDualMode || g.twoPlayerMode || presence.any(g, g.p2.x, g.p2.y, kAwayReach, kAwayReach) != 0);
            return in ? 0 : away + kAwayStride;
        }

        // adds a state to its layer (mx held, or before the threads start)
        void store(size_t layer, State const& node, SegPtr seg, Worker* w = nullptr) {
            if (layers.size() <= layer) layers.resize(layer + 1);
            auto& states = layers[layer];
            uint64_t const key = exactKey(node.g, cellOf(node.g));
            if (std::any_of(states.begin(), states.end(), [&](Stored const& s) { return s.key == key; })) return;
            // the other threads may read the state while this one still holds parts of it
            trigFillHashes(node.g);
            (void)node.g.objStateHash();
            Stored s{node, std::move(seg), key, 0};
            s.bytes = bytesOf(s.node.g) + sizeof(Stored) - sizeof(Game) + sizeof(Seg) + (s.seg ? s.seg->acts.capacity() : 0);
            storedBytes += s.bytes;
            if (states.size() < kLayerRoom || !w)
                states.push_back(std::move(s));
            else {
                Stored& old = states[w->random() % states.size()];
                storedBytes -= old.bytes;
                old = std::move(s);
            }
            if (storedBytes > memoryLimit()) trim();
        }

        // half of the memory is for the archive, the other half for the floods
        size_t memoryLimit() const { return std::max<size_t>(16, opt.memoryMb) * (size_t{1} << 20) / 2; }

        // thins the layers, the oldest first, down to 3/4 of the limit
        void trim() {
            for (size_t keep = kLayerRoom / 2; keep > 0; keep /= 2)
                for (size_t l = 1; l < layers.size(); ++l) {
                    while (layers[l].size() > keep) {
                        storedBytes -= layers[l].back().bytes;
                        layers[l].pop_back();
                    }
                    if (storedBytes <= memoryLimit() / 4 * 3) return;
                }
            for (size_t l = 1; l + 4 < layers.size() && storedBytes > memoryLimit() / 4 * 3; ++l) {
                for (Stored const& s : layers[l]) storedBytes -= s.bytes;
                layers[l].clear();
            }
        }

        size_t floodCap(size_t want, size_t stateBytes) const {
            // up to 2 children a state, next to the states themselves
            size_t const room = memoryLimit() / (workers.size() * 3 * std::max<size_t>(1, stateBytes));
            return std::min(want, std::max<size_t>(64, room));
        }

        // restarts from a layer before the wall, further back each time nothing new was reached
        void begin(Worker& w) {
            Flood& f = w.flood;
            std::lock_guard<std::mutex> lock(mx);
            int const best = bestTick.load(std::memory_order_relaxed);
            if (best != w.seenBest) {
                w.seenBest = best;
                w.back = 1;
            }
            int const wall = static_cast<int>(layers.size()) - 1;
            int layer = std::max(0, wall - static_cast<int>(w.random() % static_cast<uint64_t>(w.back + 1)));
            while (layer > 0 && layers[static_cast<size_t>(layer)].empty()) --layer;
            w.back = w.back > wall ? 1 : w.back * 2;
            auto const& roots = layers[static_cast<size_t>(layer)];
            f.tick = layer * layerTicks;
            f.base.clear();
            f.hist.clear();
            f.nCur = f.nNext = f.parent = 0;
            size_t bytes = 0;
            for (Stored const& s : roots) {
                if (f.cur.size() <= f.nCur) f.cur.emplace_back();
                f.cur[f.nCur++] = s.node;
                f.base.push_back(s.seg);
                bytes += s.bytes;
            }
            f.cap = floodCap(kCaps[w.random() % std::size(kCaps)], bytes / std::max<size_t>(1, roots.size()));
            f.swifts = swifts.on() && w.random() % 2 == 0;
            f.active = true;
            if (workers.size() > 1) {
                for (size_t i = 0; i < f.nCur; ++i) trigLocalize(f.cur[i].g, w.local);
                trigLocalFlush(w.local);
            }
        }

        // keeps the path of cur[i] when it is the furthest
        void offerBest(Flood const& f, size_t i, uint8_t const* last, bool completed) {
            int const tick = f.tick + (last ? 1 : 0);
            auto path = f.pathTo(i);
            if (last) path.second.push_back(*last);
            std::lock_guard<std::mutex> lock(mx);
            if (won || (!completed && tick <= bestTick.load(std::memory_order_relaxed))) return;
            bestSeg = std::move(path.first);
            bestTail = std::move(path.second);
            bestTick.store(tick, std::memory_order_relaxed);
            won = completed;
            improved = true;
        }

        // the furthest state of a flood that stays in the level
        void offerBest(Flood const& f) {
            if (f.tick <= bestTick.load(std::memory_order_relaxed)) return;
            for (size_t i = 0; i < f.nCur; ++i)
                if (f.cur[i].away < awayTicks) return offerBest(f, i, nullptr, false);
        }

        // steps the children of one state, false when one completes the level
        bool expand(Worker& w, State& p) {
            Flood& f = w.flood;
            Game const& g = p.g;
            bool const two = g.twoPlayerMode && g.isDualMode;
            std::array<bool, 2> free{};
            uint8_t acts[64];
            int n = 0;
            for (int b = 0; b < (two ? 4 : 2); ++b) acts[n++] = static_cast<uint8_t>(b);
            if (f.swifts) {
                bool clicksCount = false;
                if (g.trig.on)
                    for (TouchAction const& a : g.trig.r().touches) clicksCount = clicksCount || (!a.stopped && !a.paused);
                bool const modInputs = g.world && (g.world->modPlays || g.world->frameCadence > 1);
                free = {onMultiOrb(g, 0), two && onMultiOrb(g, 1)};
                auto add = [&](uint8_t b) { acts[n++] = b; };
                bool const held1 = modInputs ? g.p1Btn : g.p1.holdingJump;
                for (int other = 0; other < (two ? 2 : 1); ++other) {
                    if (free[0] || p.tokens[0] >= 1.f)
                        swifts.offer(g, 0, held1, g.isDualMode && !two, clicksCount, free[0], static_cast<uint8_t>(other << 1), add);
                    if (two && (free[1] || p.tokens[1] >= 1.f))
                        swifts.offer(g, 1, g.p2Btn, false, clicksCount, free[1], static_cast<uint8_t>(other), add);
                }
            }
            bool const look = (f.tick + 1) % kAwayStride == 0;
            for (int a = 0; a < n; ++a) {
                if (f.next.size() <= f.nNext) f.next.emplace_back();
                State& c = f.next[f.nNext];
                if (a + 1 == n)
                    std::swap(c, p);
                else
                    c = p;
                float const x = c.g.p1.x;
                stepTick(c.g, acts[a]);
                if (c.g.died || c.g.p1.x < x - kBackJump) continue;
                if (checkMenus && (look || c.g.completed) && menuViolation(c.g)) continue;
                if (c.g.completed) {
                    offerBest(f, f.parent, &acts[a], true);
                    return false;
                }
                Cell const cell = cellOf(c.g);
                int& known = f.seen[exactKey(c.g, cell)];
                if (known++) continue;
                refill(c, acts[a], free);
                if (look) c.away = awayAfter(c.g, c.away);
                if (c.away > awayMaxTicks) continue;
                f.anyInside = f.anyInside || c.away < awayTicks;
                f.steps.push_back(Step{static_cast<uint32_t>(f.parent), acts[a]});
                f.cells.push_back(cell);
                ++f.nNext;
            }
            steps.fetch_add(n, std::memory_order_relaxed);
            return true;
        }

        // keeps the states of `order` (ascending)
        static void keepOnly(Flood& f, std::vector<size_t> const& order) {
            for (size_t k = 0; k < order.size(); ++k) {
                size_t const i = order[k];
                if (i == k) continue;
                std::swap(f.next[k], f.next[i]);
                f.steps[k] = f.steps[i];
                f.cells[k] = f.cells[i];
            }
            f.nNext = order.size();
            f.steps.resize(f.nNext);
            f.cells.resize(f.nNext);
        }

        // above the cap: one random state per cell of the finest grid that fits
        void thin(Worker& w) {
            Flood& f = w.flood;
            if (f.anyInside) {
                w.order.clear();
                for (size_t i = 0; i < f.nNext; ++i)
                    if (f.next[i].away < awayTicks) w.order.push_back(i);
                if (w.order.size() < f.nNext) keepOnly(f, w.order);
            }
            if (f.nNext <= f.cap) return;
            int lo = 0;
            int hi = kMaxShift;
            while (lo < hi) {
                int const mid = (lo + hi) / 2;
                w.cellCount.clear();
                for (Cell const& c : f.cells) {
                    ++w.cellCount[c.at(mid)];
                    if (w.cellCount.size() > f.cap) break;
                }
                if (w.cellCount.size() <= f.cap)
                    hi = mid;
                else
                    lo = mid + 1;
            }
            w.order.clear();
            w.cellCount.clear();
            auto shuffle = [&](std::vector<size_t>& v) {
                for (size_t i = v.size(); i > 1; --i) std::swap(v[i - 1], v[w.random() % i]);
            };
            std::vector<size_t>& all = w.order;
            all.resize(f.nNext);
            std::iota(all.begin(), all.end(), size_t{0});
            shuffle(all);
            std::erase_if(all, [&](size_t i) { return w.cellCount[f.cells[i].at(lo)]++ > 0; });
            if (all.size() > f.cap) all.resize(f.cap);
            std::sort(all.begin(), all.end());
            keepOnly(f, all);
        }

        // at a layer: the paths become segments, and some of the states go to the archive
        void passLayer(Worker& w) {
            Flood& f = w.flood;
            std::vector<SegPtr> segs(f.nCur);
            for (size_t i = 0; i < f.nCur; ++i) {
                auto path = f.pathTo(i);
                segs[i] = std::make_shared<Seg>(std::move(path.first), std::move(path.second));
            }
            f.base = std::move(segs);
            f.hist.clear();
            offerBest(f);
            w.order.clear();
            for (size_t i = 0; i < f.nCur; ++i)
                if (f.cur[i].away < awayTicks) w.order.push_back(i);
            size_t const adds = std::min(w.order.size(), kLayerAdds);
            std::lock_guard<std::mutex> lock(mx);
            for (size_t k = 0; k < adds; ++k) {
                std::swap(w.order[k], w.order[k + w.random() % (w.order.size() - k)]);
                store(static_cast<size_t>(f.tick / layerTicks), f.cur[w.order[k]], f.base[w.order[k]], &w);
            }
        }

        // runs the floods of one thread until the search stops
        void work(Worker& w) {
            Flood& f = w.flood;
            while (!stopping()) {
                if (!f.active) begin(w);
                for (; f.parent < f.nCur; ++f.parent) {
                    if (stopping()) return;
                    if (!expand(w, f.cur[f.parent])) {
                        f.active = false;
                        stop = true;
                        return;
                    }
                }
                if (f.nNext == 0) {
                    offerBest(f);
                    f.active = false;
                    continue;
                }
                thin(w);
                std::swap(f.cur, f.next);
                f.nCur = std::exchange(f.nNext, 0);
                f.hist.push_back(std::exchange(f.steps, {}));
                f.cells.clear();
                f.seen.clear();
                f.parent = 0;
                f.anyInside = false;
                ++f.tick;
                if (f.tick % layerTicks == 0) passLayer(w);
            }
        }

        void runWorker(Worker& w) {
            if (opt.threadInit) opt.threadInit();
            while (!stopping()) try {
                    work(w);
                } catch (std::bad_alloc const&) {
                    // the memory estimate was too low: start over with less
                    w.flood = Flood{};
                    std::lock_guard<std::mutex> lock(mx);
                    opt.memoryMb = std::max<size_t>(64, opt.memoryMb / 2);
                    trim();
                }
        }

        // plays the furthest route from the start and keeps it as the result; a cancelled search has 30 ms left for it
        void verify(std::atomic<bool> const* cancel) {
            std::vector<uint8_t> route;
            {
                std::lock_guard<std::mutex> lock(mx);
                improved = false;
                route = inputsOf(bestSeg.get());
                route.insert(route.end(), bestTail.begin(), bestTail.end());
            }
            auto const t0 = Clock::now();
            Game g = start;
            size_t n = 0;
            float x = g.p1.x;
            while (n < route.size() && !g.completed) {
                if ((n & 63) == 0 && cancel && cancel->load(std::memory_order_relaxed) && since(t0) > 0.03) {
                    improved = true;
                    return;
                }
                stepTick(g, route[n]);
                if (g.died) break;
                x = g.p1.x;
                ++n;
            }
            won = g.completed && !g.died;
            if (n <= verified.inputs.size() && !won) return;
            route.resize(n);
            verified.completed = won;
            verified.inputs = std::move(route);
            verified.tick = start.tick + static_cast<int>(n);
            verified.x = x;
        }
    };

    ArchiveSearch::ArchiveSearch(Game const& start, ArchiveOptions const& options) : m_impl(std::make_unique<Impl>(start, options)) {}
    ArchiveSearch::~ArchiveSearch() = default;

    void ArchiveSearch::addRoute(std::vector<uint8_t> const& inputs) {
        Impl& m = *m_impl;
        std::lock_guard<std::mutex> lock(m.mx);
        State n = m.layers[0].front().node;
        SegPtr seg;
        std::vector<uint8_t> acts;
        int tick = 0;
        for (uint8_t b : inputs) {
            std::array<bool, 2> const free{onMultiOrb(n.g, 0), n.g.isDualMode && onMultiOrb(n.g, 1)};
            stepTick(n.g, b);
            if (n.g.died) break;
            m.refill(n, b, free);
            if ((tick + 1) % kAwayStride == 0) n.away = m.awayAfter(n.g, n.away);
            acts.push_back(b);
            ++tick;
            if (n.g.completed) break;
            if (tick % m.layerTicks != 0) continue;
            seg = std::make_shared<Seg>(std::move(seg), std::exchange(acts, {}));
            if (n.away < m.awayTicks) m.store(static_cast<size_t>(tick / m.layerTicks), n, seg);
        }
        if (m.won || (tick <= m.bestTick.load() && !n.g.completed)) return;
        m.bestSeg = std::move(seg);
        m.bestTail = std::move(acts);
        m.bestTick = tick;
        m.won = n.g.completed;
        m.improved = true;
    }

    ArchiveResult ArchiveSearch::run(double seconds, std::atomic<bool> const* cancel,
                                     std::function<void(ArchiveResult const&)> const& progress, int stopTick) {
        Impl& m = *m_impl;
        auto const t0 = Clock::now();
        auto const cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
        if (m.workers.size() > 1) g_spillEnabled.store(true, std::memory_order_relaxed);
        m.stop = m.won || cancelled();
        std::vector<std::thread> threads;
        if (!m.stop)
            for (auto& w : m.workers) {
                try {
                    threads.emplace_back([&m, &w] { m.runWorker(w); });
                } catch (std::system_error const&) {
                    break;
                }
            }
        auto lastCheck = t0 - std::chrono::hours(1);
        while (!m.stop && !threads.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (cancelled() || (seconds > 0 && since(t0) >= seconds)) break;
            bool const reached = stopTick > 0 && m.start.tick + m.bestTick.load(std::memory_order_relaxed) >= stopTick;
            if (m.improved && (reached || since(lastCheck) >= 1.0)) {
                m.verify(cancel);
                lastCheck = Clock::now();
                if (progress) {
                    m.verified.steps = m.steps;
                    progress(m.verified);
                }
            }
            if (stopTick > 0 && m.verified.tick >= stopTick) break;
        }
        m.stop = true;
        for (auto& t : threads) t.join();
        if (m.improved) m.verify(cancel);
        m.verified.steps = m.steps;
        return m.verified;
    }

    std::vector<std::vector<uint8_t>> ArchiveSearch::routes(size_t max) const {
        Impl const& m = *m_impl;
        std::lock_guard<std::mutex> lock(m.mx);
        std::vector<std::vector<uint8_t>> out;
        std::unordered_set<Seg const*> covered;  // states on the way of a route already taken
        for (size_t l = m.layers.size(); l-- > 1 && out.size() < max;)
            for (Stored const& s : m.layers[l]) {
                if (out.size() >= max) break;
                if (covered.count(s.seg.get())) continue;
                out.push_back(inputsOf(s.seg.get()));
                for (Seg const* up = s.seg.get(); up && covered.insert(up).second;) up = up->up.get();
            }
        return out;
    }

}
