// Archive search: floods from stored states without costs or kill rules. Every thread runs its own floods, they share the
// archive: a few states every 0.25 s of the level with the inputs that lead there.

#include "thread.hpp"
#include "archive.hpp"
#include "search_internal.hpp"
#include "swift.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace ap::sim {
    using namespace search_impl;

    namespace {
        using Clock = std::chrono::steady_clock;

        constexpr double kLayerSeconds = 0.25;
        constexpr size_t kLayerRoom = 48;       // states kept in a layer
        constexpr size_t kLayerAdds = 24;       // states one flood adds to a layer
        constexpr size_t kCaps[] = {300, 1000, 3000};
        constexpr size_t kSpans = 13;           // how many layers before the wall floods start: 1, 2, 4, ...
        constexpr size_t kAtSpeed = kSpans;     // or before a speed change, or from a phase (see Impl::Front)
        constexpr size_t kAtPhase = kSpans + 1;
        constexpr int kAwayStride = 8;          // ticks between two checks that the player is still in the level
        constexpr double kAwaySeconds = 0.5;    // outside for that long: dropped when other states are inside
        constexpr double kAwayMaxSeconds = 5.0;
        constexpr float kAwayReach = 300.f;
        constexpr float kBackJump = 6000.f;     // a teleport this far back loops
        constexpr int kMaxShift = 20;
        constexpr float kPlaceHeight = 15.f;    // see placeOf
        constexpr long long kBothShare = 8;     // one in so many steps goes to floods with both players at once, when each has a button
        constexpr size_t kWays = 12;            // ways kept of a player alone
        constexpr size_t kPairs = 36;           // pairs of them played together, and how many may pass
        constexpr int kPairsKept = 8;
        constexpr int kDeadAfter = 4;           // floods that must have ended early from a place before it is avoided
        constexpr float kOffPlan = 12.f;        // a planned player this far from the plan has lost it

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

        // nearly every field that decides what happens next, so only states with the same future are merged.
        // The rotation counts for little: only how a player meets a rotated hitbox, and a flyer's is another one after every
        // other way to the same place. Without `turns` it is left out.
        uint64_t exactKey(Game const& g, Cell const& cell, bool turns = false) {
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
                if (turns && !p->isBall && !p->isRobot && !p->isSpider) h = mix(h, static_cast<uint64_t>(std::lround(p->rotation / 10.f)));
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
            size_t n = sizeof(Game) + size(g.objState.items) + size(g.offsetShift.items) + size(g.triggeredIDs.items) + size(g.activatedObjectIDs.items) +
                       size(g.trig.yHist) + size(g.trig.afRing) + size(g.trig.afRingH) + size(g.trig.collided.items);
            if (!g.trig.on) return n;
            if (g.trig.h) {
                TrigHeavy const& h = *g.trig.h;
                size_t shared = sizeof(TrigHeavy) + size(h.offBits) + size(h.spawnQueue) + size(h.counts) + size(h.collisions) +
                                size(h.actBits) + size(h.items.items) + size(h.timers) + size(h.seqs.items);
                TrigMotion const& m = h.M();
                shared += (sizeof(TrigMotion) + size(m.groupOff.items) + size(m.cmds) + m.cellOv.size() * sizeof(m.cellOv.at(0)) * 4 + size(m.movedGroups)) /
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

        struct State {
            Game g;
            PressMeters meters;
            int away = 0;  // ticks outside the level
            uint64_t phase = 0;  // where and when the last speed change was met: states with the same one have the same x at every tick
            uint64_t phaseBefore = 0;
        };

        uint64_t phaseOf(Game const& g) {
            auto place = [](float x) { return static_cast<uint64_t>(std::lround(x * 50.f)); };
            return mix(mix(static_cast<uint64_t>(g.tick), place(g.p1.x)), g.isDualMode ? place(g.p2.x) : 0) | 1;
        }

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

        // where the states of a flood were at a layer, and which state of the layer before each comes from
        struct Trail {
            int tick = 0;
            std::vector<uint32_t> up;
            std::vector<std::array<uint64_t, 2>> places;
        };

        // rough place of a player at a layer: height, gravity and game mode
        uint64_t placeOf(Game const& g, int player, int layer) {
            Player const& p = player == 0 ? g.p1 : g.p2;
            int const mode = p.isShip ? 1 : p.isBall ? 2 : p.isBird ? 3 : p.isDart ? 4 : p.isRobot ? 5 : p.isSpider ? 6 : p.isSwing ? 7 : 0;
            return mix(static_cast<uint64_t>(layer) * 16u + static_cast<uint64_t>(mode) * 2u + static_cast<uint64_t>(player),
                       static_cast<uint64_t>(static_cast<int64_t>(std::floor(p.y / kPlaceHeight))) * 2u + (p.isUpsideDown ? 1u : 0u));
        }

        // one flood of a thread, kept between runs. Its states stay where they are and are passed on by pointer.
        struct Flood {
            bool active = false;
            int tick = 0;      // ticks since the start state
            size_t cap = 0;
            size_t width = 0;  // index into kCaps
            size_t span = 0;   // see kSpans
            int bestThen = 0;  // furthest tick of the search when it began
            bool swifts = false;
            std::deque<State> slots;
            std::vector<State*> unused;  // the last one freed is taken first, it is still in the cache
            std::vector<State*> cur;     // nullptr once expanded
            std::vector<State*> next;
            size_t parent = 0;  // next state to expand
            size_t inside = SIZE_MAX;  // the first state expanded in this tick that was in the level
            bool anyInside = false;
            // Two players with a button each: each is planned alone first, while nothing kills the other, and the plans are
            // played together. When none of them fit, the other player is searched along a plan of the first. Gaps that both
            // must pass at the same time are found one after the other.
            enum class Stage : uint8_t { Both, Lead, Follow } stage = Stage::Both;
            int lead = 0;     // player planned first, 1 or 2
            int idle = 0;     // what the other one does meanwhile: 0 nothing, 1 holds, n: changes every n - 1 ticks
            int from = 0;     // tick of the root
            int until = 0;    // tick the plan should get to
            int goal = 0;     // tick where the floods were stuck when it began
            int stale = 0;    // tick where the best route makes it useless
            bool done = false;    // a player alone got to the end of the level
            bool strict = false;  // nothing more is tried from a root where one player alone does not get past the goal
            uint64_t rootKey = 0;
            State root;
            SegPtr rootSeg;
            std::array<std::vector<std::vector<uint8_t>>, 2> ways;  // for each player alone
            std::vector<uint8_t> plan;
            std::vector<float> planY;    // the height of the lead after each tick of it
            std::vector<uint8_t> owner;  // see TollMap::owners
            std::vector<SegPtr> base;             // path to each state of the last layer passed
            std::vector<std::vector<Step>> hist;  // steps since then
            std::vector<Step> steps;
            std::vector<Cell> cells;
            CountTable seen;
            bool turns = false;         // states that differ in rotation are kept apart
            bool avoid = false;         // leave out the places known to end early, see Impl::Place
            std::vector<Trail> trail;
            size_t trailHist = 0;       // steps in `hist` at the last layer of the trail
            bool dual = false;          // at the last layer of the trail

            State* take() {
                if (unused.empty()) return &slots.emplace_back();
                State* const s = unused.back();
                unused.pop_back();
                return s;
            }
            // the shared parts are let go, so that their other owner can write to them without a copy
            void drop(State* s) {
                Arena::clearRefs(&s->g);
                unused.push_back(s);
            }
            void dropAll(std::vector<State*>& states) {
                for (State* s : states)
                    if (s) drop(s);
                states.clear();
            }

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
            int seenBest = 0;
            std::array<int, 2> stuck{};  // times a player alone did not get past the goal since then
            // Floods differ in cost by a factor of 1000: by width, by the way to the wall, and with both players at once. So
            // each kind gets its share of the steps, not of the floods, else two or three of them take all the time.
            std::array<long long, std::size(kCaps)> widthSteps{};
            std::array<long long, kSpans + 2> spanSteps{};  // since seenBest
            long long bothSteps = 0;     // of floods with two players with a button each at once, and of all with such
            long long pairSteps = 0;
            std::array<Flood, 2> floods;  // the second one is for both players at once, and waits while it is over its share
            size_t turn = 0;
            CountTable cellCount;
            std::vector<size_t> order;
            TrigLocalCtx local;

            uint64_t random() { return KeyHash::splitmix(rng++); }
            Flood& flood() { return floods[turn]; }
        };

        ArchiveOptions opt;
        Game start;
        double tps = 240.0;
        int layerTicks = 60;
        int awayTicks = 120;
        int awayMaxTicks = 1200;
        bool checkMenus = false;
        float endZoneX = std::numeric_limits<float>::infinity();
        LevelPresence presence;
        LaneMap lane;
        TollMap tolls;
        PortalRule portals;
        SwiftRules rules;
        SwiftTable swifts;
        std::vector<std::array<float, 3>> closed;  // teleports not to take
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
        // a run with a step budget: the count it ends at, and the tick (since the start) that ends it early; 0: none
        long long stepLimit = 0;
        int tickLimit = 0;

        Impl(Game const& from, ArchiveOptions const& options) : opt(options), start(from) {
            World const* const world = start.world;
            tps = opt.tps == 240.0 && world && world->tps != 240.0 ? world->tps : opt.tps;
            if (!(tps > 0.0) || !std::isfinite(tps)) tps = 240.0;
            auto ticks = [&](double seconds) { return std::max(4, static_cast<int>(std::lround(tps * seconds))); };
            layerTicks = ticks(kLayerSeconds);
            awayTicks = ticks(kAwaySeconds);
            awayMaxTicks = ticks(kAwayMaxSeconds);
            rules = SwiftRules(opt.swift, tps, opt.maxCps, opt.maxRate);
            if (rules.on) swifts.fill(rules.maxPresses);
            if (world && !world->platformer) {
                checkMenus = !world->menus.empty() || !world->ldmTouch.empty();
                presence.build(*world);
                if (opt.keepLane) lane.build(*world);
                if (opt.payTolls) tolls.build(*world);
                if (opt.antiSecretWay) portals.build(*world);
                float const endX = endActivationX(*world);
                endZoneX = (std::isfinite(endX) ? endX : world->length - 300.f) - 900.f;
            }
            workers.resize(static_cast<size_t>(std::max(1, opt.threads)));
            for (size_t i = 0; i < workers.size(); ++i) workers[i].rng = mix(opt.seed, i);
            State root;
            root.g = start;
            root.meters = metersAfter(opt.priorInputs, rules, start.tick);
            layers.resize(1);
            store(0, root, nullptr);
            verified.x = start.p1.x;
            verified.tick = start.tick;
        }

        bool stopping() const {
            if (stop.load(std::memory_order_relaxed)) return true;
            // the workers end these runs themselves: the thread that waits for them looks only every few ms
            return stepLimit > 0 && (steps.load(std::memory_order_relaxed) >= stepLimit ||
                                     (tickLimit > 0 && bestTick.load(std::memory_order_relaxed) >= tickLimit));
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
            // the other threads may read the state while this one still holds parts of it
            trigFillHashes(node.g);
            (void)node.g.objStateHash();
            for (Stored& s : states)
                if (s.key == key) {
                    // the same state again: the way that leaves more clicks to spend, with its own rotation
                    if (loadOf(node) < loadOf(s.node)) {
                        s.node = node;
                        s.seg = std::move(seg);
                    }
                    return;
                }
            Stored s{node, std::move(seg), key, 0};
            s.bytes = bytesOf(s.node.g) + sizeof(Stored) - sizeof(Game) + sizeof(Seg) + (s.seg ? s.seg->acts.capacity() : 0);
            storedBytes += s.bytes;
            notePhase(layer, s.node.phase);
            if (s.node.phaseBefore != 0) fronts[s.node.phaseBefore].over = true;
            if (states.size() < kLayerRoom || !w)
                states.push_back(std::move(s));
            else {
                // from the phase with the most of them, so that none is crowded out
                auto count = [&](uint64_t phase) { return std::count_if(states.begin(), states.end(), [&](Stored const& o) { return o.node.phase == phase; }); };
                size_t drop = w->random() % states.size();
                for (int i = 0; i < 3; ++i) {
                    size_t const other = w->random() % states.size();
                    if (count(states[other].node.phase) > count(states[drop].node.phase)) drop = other;
                }
                Stored& old = states[drop];
                storedBytes -= old.bytes;
                old = std::move(s);
            }
            if (storedBytes > memoryLimit()) trim();
        }

        // what a state has used up of the click limits, both players
        int loadOf(State const& s) const { return s.meters[0].debt(s.g.tick, rules) + s.meters[1].debt(s.g.tick, rules); }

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
            // up to 2 children a state, next to the states themselves and those of the flood that waits
            size_t const room = memoryLimit() / (workers.size() * 4 * std::max<size_t>(1, stateBytes));
            return std::min(want, std::max<size_t>(64, room));
        }

        static size_t pickWidth(Worker const& w) {
            return static_cast<size_t>(std::min_element(w.widthSteps.begin(), w.widthSteps.end()) - w.widthSteps.begin());
        }

        // where the next flood starts: the span with the fewest steps so far, and about those of its next flood
        size_t pickSpan(Worker const& w, int wall) const {
            size_t pick = 0;
            long long least = std::numeric_limits<long long>::max();
            for (size_t k = 0; k < w.spanSteps.size(); ++k) {
                if (k > 0 && k < kSpans && (1 << (k - 1)) > wall) continue;
                long long const way = k < kSpans ? 1LL << k : 16;
                long long const cost = w.spanSteps[k] + way * layerTicks * static_cast<long long>(kCaps[0]) * 2;
                if (cost >= least) continue;
                least = cost;
                pick = k;
            }
            return pick;
        }

        void count(Worker& w, long long n) {
            Flood const& f = w.flood();
            steps.fetch_add(n, std::memory_order_relaxed);
            w.widthSteps[f.width] += n;
            w.spanSteps[f.span] += n;
        }

        // Some gaps can only be passed when a tick falls on the right place, so the stored states of each phase (see
        // State::phase) get their own share of the floods, from where that phase got to.
        struct Front {
            int layer = 0;
            int tries = 0;  // floods since it got further
            bool over = false;  // met the next speed change
        };
        static constexpr int kPhaseLayers = 80;  // a phase this far behind the wall is given up
        std::unordered_map<uint64_t, Front> fronts;

        void notePhase(size_t layer, uint64_t phase) {
            Front& f = fronts[phase];
            if (static_cast<int>(layer) <= f.layer) return;
            f.layer = static_cast<int>(layer);
            f.tries = 0;
        }

        // a phase to go on with, 0 when there is no choice
        uint64_t pickPhase(Worker& w, int wall) {
            uint64_t pick = 0;
            int least = std::numeric_limits<int>::max();
            int count = 0;
            for (auto const& [phase, f] : fronts) {
                if (phase == 0 || f.over || f.layer < wall - kPhaseLayers) continue;
                ++count;
                int const rank = f.tries * 4 + (wall - f.layer) / 2 + static_cast<int>(w.random() % 8);
                if (rank >= least) continue;
                least = rank;
                pick = phase;
            }
            return count > 1 ? pick : 0;
        }

        // The tick a speed change is met decides where the player is at every later tick, no input in between can shift
        // it again. Goes back over `count` changes of the stored states, to one second before the last of them.
        int beforeSpeedChange(int layer, int count) const {
            float speed = 0.f;
            for (; layer > 0; --layer) {
                if (layers[static_cast<size_t>(layer)].empty()) continue;
                float const s = layers[static_cast<size_t>(layer)].front().node.g.p1.playerSpeed;
                if (speed != 0.f && s != speed && --count == 0) break;
                speed = s;
            }
            return layer - static_cast<int>(1.0 / kLayerSeconds);
        }

        // Floods keep going where a player can live for a while but never gets on: along the floor under the way, past a
        // portal it had to take. So for each place at a layer it is kept how far the floods got from there. One that ended
        // early each time, while others of its layer got further, is left out by most floods.
        struct Place {
            int reach = 0;
            int ends = 0;
        };
        std::unordered_map<uint64_t, Place> places;
        std::array<std::vector<int>, 2> layerReach;  // furthest from any place of the layer, by player
        std::unordered_map<uint64_t, int> rootEnds;  // how often a player alone was stuck from a stored state

        bool deadEnd(uint64_t place, int player, size_t layer) const {
            auto const& top = layerReach[static_cast<size_t>(player)];
            if (layer >= top.size()) return false;
            auto const it = places.find(place);
            return it != places.end() && it->second.ends >= kDeadAfter && it->second.reach + layerTicks < top[layer];
        }

        // at a layer: drops the states at dead ends, unless all are, and notes where the others are
        void noteTrail(Worker& w) {
            Flood& f = w.flood();
            int const layer = f.tick / layerTicks;
            std::vector<std::array<uint64_t, 2>> at(f.cur.size());
            for (size_t i = 0; i < f.cur.size(); ++i)
                for (int player = 0; player < 2; ++player) at[i][static_cast<size_t>(player)] = placeOf(f.cur[i]->g, player, layer);
            if (f.avoid) {
                w.order.clear();
                {
                    std::lock_guard<std::mutex> lock(mx);
                    for (size_t i = 0; i < f.cur.size(); ++i) {
                        bool dead = false;
                        for (int player = 0; player < (f.cur[i]->g.isDualMode ? 2 : 1); ++player)
                            dead = dead || ((f.stage != Flood::Stage::Lead || player + 1 == f.lead) && deadEnd(at[i][static_cast<size_t>(player)], player, static_cast<size_t>(layer)));
                        if (!dead) w.order.push_back(i);
                    }
                }
                if (!w.order.empty() && w.order.size() < f.cur.size()) {
                    for (size_t k = 0; k < w.order.size(); ++k) {
                        size_t const i = w.order[k];
                        if (i == k) continue;
                        std::swap(f.cur[k], f.cur[i]);
                        if (!f.hist.empty()) f.hist.back()[k] = f.hist.back()[i];
                        at[k] = at[i];
                    }
                    for (size_t k = w.order.size(); k < f.cur.size(); ++k) f.drop(f.cur[k]);
                    f.cur.resize(w.order.size());
                    at.resize(f.cur.size());
                }
            }
            f.dual = f.cur[0]->g.isDualMode;
            Trail t{f.tick, std::vector<uint32_t>(f.cur.size()), std::move(at)};
            for (size_t i = 0; i < f.cur.size(); ++i) t.up[i] = ancestor(f, i);
            f.trail.push_back(std::move(t));
            f.trailHist = f.hist.size();
        }

        // index of the state at the last layer of the trail that cur[i] comes from
        static uint32_t ancestor(Flood const& f, size_t i) {
            for (size_t t = f.hist.size(); t-- > f.trailHist;) i = f.hist[t][i].parent;
            return static_cast<uint32_t>(i);
        }

        // at the end of a flood, or of its first player
        void learn(Flood& f) {
            if (f.trail.empty()) return;
            bool const both = f.stage == Flood::Stage::Both && f.dual;
            std::unordered_map<uint64_t, std::pair<int, int>> found;  // place: reach, and its layer * 2 + player
            std::vector<int> reach(f.trail.back().up.size(), f.trail.back().tick);
            for (size_t i = 0; i < f.cur.size(); ++i) reach[ancestor(f, i)] = f.tick;
            for (size_t l = f.trail.size(); l-- > 0;) {
                Trail const& t = f.trail[l];
                std::vector<int> before(l > 0 ? f.trail[l - 1].up.size() : 0, l > 0 ? f.trail[l - 1].tick : 0);
                for (size_t i = 0; i < reach.size(); ++i) {
                    for (int player = 0; player < (f.dual ? 2 : 1); ++player) {
                        if (f.stage == Flood::Stage::Lead && player + 1 != f.lead) continue;
                        auto& at = found[t.places[i][static_cast<size_t>(player)]];
                        at = {std::max(at.first, reach[i]), t.tick / layerTicks * 2 + player};
                    }
                    if (l > 0) before[t.up[i]] = std::max(before[t.up[i]], reach[i]);
                }
                reach = std::move(before);
            }
            std::lock_guard<std::mutex> lock(mx);
            for (auto const& [place, at] : found) {
                Place& p = places[place];
                p.reach = std::max(p.reach, at.first);
                int const player = at.second & 1;
                // it is not known which of two players a flood with both ended for
                p.ends += !both && (f.stage != Flood::Stage::Follow || player + 1 != f.lead);
                auto& top = layerReach[static_cast<size_t>(player)];
                size_t const layer = static_cast<size_t>(at.second / 2);
                if (top.size() <= layer) top.resize(layer + 1, 0);
                top[layer] = std::max(top[layer], at.first);
            }
            f.trail.clear();
        }

        // back to the root of a flood that plans one player first
        static void restart(Flood& f) {
            f.dropAll(f.cur);
            f.dropAll(f.next);
            f.cur.push_back(f.take());
            *f.cur[0] = f.root;
            f.parent = 0;
            f.inside = SIZE_MAX;
            f.base.assign(1, f.rootSeg);
            f.hist.clear();
            f.steps.clear();
            f.cells.clear();
            f.seen.clear();
            f.anyInside = false;
            f.tick = f.from;
            f.trail.clear();
            f.trailHist = 0;
        }

        // one of the ways of the lead becomes the plan
        void follow(Worker& w) {
            Flood& f = w.flood();
            auto const& ways = f.ways[static_cast<size_t>(f.lead - 1)];
            f.plan = ways[w.random() % ways.size()];
            f.stage = Flood::Stage::Follow;
            f.planY.clear();
            Game g = f.root.g;
            g.ghost = static_cast<uint8_t>(3 - f.lead);
            for (uint8_t b : f.plan) {
                stepTick(g, b);
                f.planY.push_back(leader(f, g).y);
            }
            restart(f);
        }

        // One player got as reached as it can, or reached enough. The other one is tried alone as well before the two are put
        // together: most states near a wall are lost for one of them, and that is cheap to find out.
        void leadEnded(Worker& w) {
            Flood& f = w.flood();
            learn(f);
            size_t const me = static_cast<size_t>(f.lead - 1);
            bool const reached = f.done || f.tick > f.goal || f.tick >= f.until;
            if (!reached) {
                ++w.stuck[me];
                std::lock_guard<std::mutex> lock(mx);
                ++rootEnds[mix(f.rootKey, me)];
            }
            if (!reached && f.strict) {
                f.active = false;
                return;
            }
            bool const atEnd = f.tick >= f.until;  // else the states are used up, only their ways are left
            for (size_t k = 0; k < kWays; ++k) {
                size_t pick = w.random() % f.cur.size();
                if (size_t const other = w.random() % f.cur.size(); atEnd && loadOf(*f.cur[other]) < loadOf(*f.cur[pick])) pick = other;
                f.ways[me].push_back(f.pathTo(pick).second);
            }
            if (!reached || f.done) return follow(w);
            if (f.ways[1 - me].empty()) {
                f.lead = 3 - f.lead;
                restart(f);
                f.cur[0]->g.ghost = static_cast<uint8_t>(3 - f.lead);
                return;
            }
            if (pairUp(w))
                f.active = false;
            else
                follow(w);
        }

        // Plays ways of the two players together and keeps the states they lead to; false if none gets past the goal.
        bool pairUp(Worker& w) {
            Flood& f = w.flood();
            auto const& [ways1, ways2] = f.ways;
            int passed = 0;
            for (size_t k = 0; k < kPairs && passed < kPairsKept && !stopping(); ++k) {
                auto const& way1 = ways1[k % ways1.size()];
                auto const& way2 = ways2[(k + k / ways1.size()) % ways2.size()];
                State s = f.root;
                SegPtr seg = f.rootSeg;
                std::vector<uint8_t> acts;
                int tick = f.from;
                size_t const n = std::min(way1.size(), way2.size());
                for (size_t t = 0; t < n && !s.g.completed; ++t) {
                    uint8_t const swift1 = way1[t] & ~3;
                    uint8_t const swift2 = way2[t] & ~3;
                    if (swift1 && swift2) break;
                    uint8_t const act = static_cast<uint8_t>((way1[t] & 1) | (way2[t] & 2) | swift1 | swift2);
                    bool const look = (tick + 1) % kAwayStride == 0;
                    PortalRule::Near before;
                    portals.look(s.g, before);
                    if (!step(s, act, look) || refused(s.g, before, f, 0, look)) break;
                    acts.push_back(act);
                    ++tick;
                    if (s.g.completed || tick % layerTicks != 0) continue;
                    seg = std::make_shared<Seg>(std::move(seg), std::exchange(acts, {}));
                    if (s.away >= awayTicks) continue;
                    std::lock_guard<std::mutex> lock(mx);
                    store(static_cast<size_t>(tick / layerTicks), s, seg, &w);
                }
                count(w, tick - f.from);
                if (s.g.completed || (tick > f.goal && s.away < awayTicks)) ++passed;
                offer(seg, std::move(acts), tick, s.g.completed);
                if (s.g.completed) stop = true;
            }
            return passed > 0;
        }

        // one tick of a state and its bookkeeping like in expand, false when a player dies or a teleport leads back
        bool step(State& s, uint8_t act, bool look) {
            float const x = s.g.p1.x;
            float const y = s.g.p1.y;
            float const speed = s.g.p1.playerSpeed;
            float const speed2 = s.g.p2.playerSpeed;
            uint8_t const held = heldButtons(s.g);
            int const tick = s.g.tick;
            stepTick(s.g, act);
            if (s.g.died || s.g.p1.x < x - kBackJump) return false;
            if (std::any_of(closed.begin(), closed.end(), [&](auto const& t) { return takesTeleport(t, x, y, s.g.p1.y); })) return false;
            if (s.g.p1.playerSpeed != speed || s.g.p2.playerSpeed != speed2) s.phaseBefore = std::exchange(s.phase, phaseOf(s.g));
            noteTick(s.meters, tick, held, act, rules);
            if (look) s.away = awayAfter(s.g, s.away);
            return s.away <= awayMaxTicks;
        }

        // the rules a living state must keep, `before`: from the tick before, `lead`: only this player counts
        bool refused(Game const& g, PortalRule::Near const& before, Flood const& f, int lead, bool look) const {
            if (!g.completed) {
                if (g.p1.x < endZoneX && (lead != 0 ? portals.missedBy(g, before, lead, (lead == 1 ? f.root.g.p2 : f.root.g.p1).y)
                                                    : portals.missed(g, before, opt.soloPortals)) >= 0) return true;
                if (lead != 0 ? lane.left(lead == 1 ? g.p1 : g.p2) || tolls.missedBy(g, lead, f.owner) : lane.left(g) || tolls.missed(g)) return true;
            }
            return checkMenus && (look || g.completed) && menuViolation(g);
        }

        static Player const& leader(Flood const& f, Game const& g) { return f.lead == 1 ? g.p1 : g.p2; }

        static uint8_t idleBits(Flood const& f) {
            bool const down = f.idle < 2 ? f.idle == 1 : (f.tick / (f.idle - 1)) % 2 == 0;
            return down ? static_cast<uint8_t>(3 - f.lead) : 0;
        }

        // restarts from a layer before the wall
        void begin(Worker& w) {
            Flood& f = w.flood();
            std::lock_guard<std::mutex> lock(mx);
            int const best = bestTick.load(std::memory_order_relaxed);
            if (best != w.seenBest) {
                w.seenBest = best;
                w.stuck = {};
                w.spanSteps = {};
            }
            int const wall = static_cast<int>(layers.size()) - 1;
            f.span = pickSpan(w, wall);
            f.bestThen = best;
            uint64_t phase = 0;
            int layer = wall;
            if (f.span == kAtPhase)
                phase = pickPhase(w, wall);
            else if (f.span == kAtSpeed)
                layer = beforeSpeedChange(wall, 1 + static_cast<int>(w.random() % 3)) - static_cast<int>(w.random() % 8);
            else {
                int const half = (1 << f.span) / 2;  // further back than the span before
                layer -= f.span == 0 ? static_cast<int>(w.random() % 2) : half + 1 + static_cast<int>(w.random() % static_cast<uint64_t>(half));
            }
            layer = std::max(0, layer);
            auto has = [&](int l) {
                auto const& all = layers[static_cast<size_t>(l)];
                return std::any_of(all.begin(), all.end(), [&](Stored const& s) { return s.node.phase == phase; });
            };
            if (phase != 0) {
                Front& front = fronts[phase];
                int const back = 1 << std::min(5, ++front.tries / 2);
                layer = std::clamp(front.layer - static_cast<int>(w.random() % static_cast<uint64_t>(back + 1)), 0, wall);
                while (layer < front.layer && !has(layer)) ++layer;
                if (!has(layer)) phase = 0;
            }
            while (layer > 0 && layers[static_cast<size_t>(layer)].empty()) --layer;
            auto const& roots = layers[static_cast<size_t>(layer)];
            f.tick = layer * layerTicks;
            f.base.clear();
            f.hist.clear();
            f.dropAll(f.cur);
            f.dropAll(f.next);
            f.parent = 0;
            f.inside = SIZE_MAX;
            size_t bytes = 0;
            std::vector<uint64_t> keys;
            for (Stored const& s : roots) {
                if (phase != 0 && s.node.phase != phase) continue;
                f.cur.push_back(f.take());
                *f.cur.back() = s.node;
                f.base.push_back(s.seg);
                keys.push_back(s.key);
                bytes += s.bytes;
            }
            f.width = pickWidth(w);
            f.cap = floodCap(kCaps[f.width], bytes / std::max<size_t>(1, f.cur.size()));
            f.swifts = rules.on && w.random() % 2 == 0;
            f.active = true;
            f.stage = Flood::Stage::Both;
            f.trail.clear();
            f.trailHist = 0;
            f.avoid = w.random() % 4 != 0;
            f.turns = w.random() % 8 == 0;
            if (Game const& g = f.cur[0]->g; g.twoPlayerMode && g.isDualMode && w.turn == 0) {
                // the stored state from where the players were stuck the least
                auto ends = [&](size_t i, size_t player) {
                    auto const it = rootEnds.find(mix(keys[i], player));
                    return it == rootEnds.end() ? 0 : it->second;
                };
                size_t i = w.random() % f.cur.size();
                for (int k = 0; k < 6; ++k)
                    if (size_t const other = w.random() % f.cur.size(); ends(other, 0) + ends(other, 1) < ends(i, 0) + ends(i, 1)) i = other;
                f.rootKey = keys[i];
                f.goal = phase != 0 ? fronts[phase].layer * layerTicks : best;
                f.strict = w.random() % 4 != 0;
                f.stale = std::numeric_limits<int>::max();
                f.done = false;
                f.ways = {};
                f.root = *f.cur[i];
                f.rootSeg = f.base[i];
                f.stage = Flood::Stage::Lead;
                f.lead = 1 + static_cast<int>(w.random() % 2);
                // the one that fails more goes first
                if (w.stuck[0] != w.stuck[1] && w.random() % 4 != 0) f.lead = w.stuck[0] > w.stuck[1] ? 1 : 2;
                f.idle = static_cast<int>(w.random() % 10);
                f.from = f.tick;
                f.until = (std::max(layer, phase != 0 ? fronts[phase].layer : wall) + 1 + static_cast<int>(w.random() % 2)) * layerTicks;
                f.cap = floodCap(kCaps[f.width], f.root.g.trig.on ? bytesOf(f.root.g) : sizeof(Stored));
                if (phase == 0) f.stale = f.until;
                tolls.owners(f.root.g, f.owner);
                restart(f);
                f.cur[0]->g.ghost = static_cast<uint8_t>(3 - f.lead);
            }
            if (workers.size() > 1) {
                for (State* s : f.cur) trigLocalize(s->g, w.local);
                trigLocalFlush(w.local);
            }
        }

        // keeps the path of cur[i] when it is the furthest
        void offerBest(Flood const& f, size_t i, uint8_t const* last, bool completed) {
            auto path = f.pathTo(i);
            if (last) path.second.push_back(*last);
            offer(std::move(path.first), std::move(path.second), f.tick + (last ? 1 : 0), completed);
        }

        void offer(SegPtr seg, std::vector<uint8_t> tail, int tick, bool completed) {
            std::lock_guard<std::mutex> lock(mx);
            if (won || (!completed && tick <= bestTick.load(std::memory_order_relaxed))) return;
            bestSeg = std::move(seg);
            bestTail = std::move(tail);
            bestTick.store(tick, std::memory_order_relaxed);
            won = completed;
            improved = true;
        }

        // the furthest state of a flood that stays in the level
        void offerBest(Flood const& f) {
            if (f.tick <= bestTick.load(std::memory_order_relaxed)) return;
            for (size_t i = 0; i < f.cur.size(); ++i)
                if (f.cur[i]->away < awayTicks) return offerBest(f, i, nullptr, false);
        }

        // steps the children of one state, which is used up by them; false when one completes the level
        bool expand(Worker& w) {
            Flood& f = w.flood();
            State* const parent = std::exchange(f.cur[f.parent], nullptr);
            State& p = *parent;
            if (f.inside == SIZE_MAX && p.away < awayTicks) f.inside = f.parent;
            Game& g = p.g;
            bool const two = g.twoPlayerMode && g.isDualMode;
            uint8_t const held = heldButtons(g);
            int const tick = g.tick;
            uint8_t acts[kMaxActs];
            int n = 0;
            // no gap between plain presses, like the last rungs of the beam: only the click limits
            for (int b = 0; b < (two ? 4 : 2); ++b) {
                bool const ok = (!(b & 1 & ~held) || p.meters[0].allows(tick, 1, false, rules)) &&
                                (!(b & 2 & ~held) || p.meters[1].allows(tick, 1, false, rules));
                if (ok) acts[n++] = static_cast<uint8_t>(b);
            }
            if (f.swifts) {
                bool clicksCount = false;
                if (g.trig.on)
                    for (TouchAction const& a : g.trig.r().touches) clicksCount = clicksCount || (!a.stopped && !a.paused);
                offerSwifts(g, two, clicksCount, swifts, rules, p.meters, tick, [](int, bool) { return true; },
                            [&](uint8_t b) { acts[n++] = b; });
            }
            bool const leads = f.stage == Flood::Stage::Lead;
            if (leads) {
                uint8_t const other = static_cast<uint8_t>(3 - f.lead);
                uint8_t const idle = idleBits(f);
                int kept = 0;
                for (int a = 0; a < n; ++a) {
                    SwiftSeq const* const s = swiftOf(acts[a]);
                    if (s && !(f.lead == 1 ? s->p2 : s->p1).empty()) continue;
                    uint8_t const b = static_cast<uint8_t>((acts[a] & ~other) | idle);
                    if (std::find(acts, acts + kept, b) == acts + kept) acts[kept++] = b;
                }
                n = kept;
            } else if (size_t const at = static_cast<size_t>(f.tick - f.from); f.stage == Flood::Stage::Follow && at < f.plan.size()) {
                uint8_t const planned = f.plan[at];
                uint8_t const other = static_cast<uint8_t>(3 - f.lead);
                if (swiftOf(planned)) {
                    // the lead may have been turned to the other button, and then clicked at another time than planned
                    size_t const lead = static_cast<size_t>(f.lead - 1);
                    bool const fits = p.meters[lead].allows(tick, pressesInTick(planned, f.lead - 1, (held & f.lead) != 0), true, rules, true);
                    bool const press = (held & other) || p.meters[1 - lead].allows(tick, 1, false, rules);
                    n = 0;
                    if (fits) acts[n++] = static_cast<uint8_t>(planned & ~other);
                    if (fits && press) acts[n++] = static_cast<uint8_t>(planned | other);
                } else {
                    n = static_cast<int>(std::remove_if(acts, acts + n, [&](uint8_t b) {
                        if ((b ^ planned) & f.lead) return true;
                        SwiftSeq const* const s = swiftOf(b);
                        return s && !(f.lead == 1 ? s->p1 : s->p2).empty();
                    }) - acts);
                }
            }
            bool const follows = f.stage == Flood::Stage::Follow && static_cast<size_t>(f.tick - f.from) < f.plan.size();
            PortalRule::Near before;
            portals.look(g, before);
            bool const look = (f.tick + 1) % kAwayStride == 0;
            State* slot = nullptr;  // for the next child
            for (int a = 0; a < n; ++a) {
                if (a + 1 == n && !follows) {
                    if (slot) f.drop(slot);
                    slot = parent;
                } else {
                    if (!slot) slot = f.take();
                    *slot = p;
                }
                float const x = slot->g.p1.x;
                float const y = slot->g.p1.y;
                float const speed = slot->g.p1.playerSpeed;
                float const speed2 = slot->g.p2.playerSpeed;
                stepTick(slot->g, acts[a]);
                if (follows) {
                    // A portal the other one takes can turn the lead's gravity as well: then the other button keeps it on its way.
                    float const aim = f.planY[static_cast<size_t>(f.tick - f.from)];
                    auto const off = [&](Game const& c) { return c.died ? 1e9f : std::fabs(leader(f, c).y - aim); };
                    float const planned = off(slot->g);
                    SwiftSeq const* const s = swiftOf(acts[a]);
                    uint8_t const other = acts[a] ^ static_cast<uint8_t>(f.lead);
                    if (planned > 0.01f && !(s && !(f.lead == 1 ? s->p1 : s->p2).empty()) &&
                        (!(other & f.lead & ~held) || p.meters[static_cast<size_t>(f.lead - 1)].allows(tick, 1, false, rules))) {
                        State* const turned = f.take();
                        *turned = p;
                        stepTick(turned->g, other);
                        if (off(turned->g) < planned) {
                            f.drop(std::exchange(slot, turned));
                            acts[a] = other;
                        } else
                            f.drop(turned);
                    }
                    if (off(slot->g) > kOffPlan) continue;
                }
                State& c = *slot;
                if (c.g.died || c.g.p1.x < x - kBackJump || refused(c.g, before, f, leads ? f.lead : 0, look)) continue;
                if (std::any_of(closed.begin(), closed.end(), [&](auto const& t) { return takesTeleport(t, x, y, c.g.p1.y); })) continue;
                if (c.g.completed && leads) {
                    f.done = true;  // the other player's turn: the plan ends here
                    continue;
                }
                if (c.g.completed) {
                    offerBest(f, f.parent, &acts[a], true);
                    return false;
                }
                Cell const cell = cellOf(c.g);
                if (c.g.p1.playerSpeed != speed || (two && c.g.p2.playerSpeed != speed2)) c.phaseBefore = std::exchange(c.phase, phaseOf(c.g));
                noteTick(c.meters, tick, held, acts[a], rules);
                if (look && !leads) c.away = awayAfter(c.g, c.away);
                if (c.away > awayMaxTicks) continue;
                int& known = f.seen[exactKey(c.g, cell, f.turns)];
                if (known != 0) {
                    // the same state again: the way with fewer clicks lately has more left to spend
                    size_t const same = static_cast<size_t>(known - 1);
                    if (loadOf(c) < loadOf(*f.next[same])) {
                        std::swap(f.next[same], slot);
                        f.steps[same] = Step{static_cast<uint32_t>(f.parent), acts[a]};
                    }
                    continue;
                }
                known = static_cast<int>(f.next.size()) + 1;
                f.anyInside = f.anyInside || c.away < awayTicks;
                f.steps.push_back(Step{static_cast<uint32_t>(f.parent), acts[a]});
                f.cells.push_back(cell);
                f.next.push_back(std::exchange(slot, nullptr));
            }
            if (slot) f.drop(slot);
            if (n == 0 || follows) f.drop(parent);
            count(w, n);
            if (two) {
                w.pairSteps += n;
                if (f.stage == Flood::Stage::Both) w.bothSteps += n;
            }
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
            for (size_t k = order.size(); k < f.next.size(); ++k) f.drop(f.next[k]);
            f.next.resize(order.size());
            f.steps.resize(order.size());
            f.cells.resize(order.size());
        }

        // above the cap: one random state per cell of the finest grid that fits
        void thin(Worker& w) {
            Flood& f = w.flood();
            if (f.anyInside) {
                w.order.clear();
                for (size_t i = 0; i < f.next.size(); ++i)
                    if (f.next[i]->away < awayTicks) w.order.push_back(i);
                if (w.order.size() < f.next.size()) keepOnly(f, w.order);
            }
            if (f.next.size() <= f.cap) return;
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
            all.resize(f.next.size());
            std::iota(all.begin(), all.end(), size_t{0});
            shuffle(all);
            // In most cells the one with the fewest clicks lately: random floods would otherwise run into the click limits
            // all the time. In the others any one, a wall may need the clicks.
            size_t kept = 0;
            for (size_t const i : all) {
                int& pick = w.cellCount[f.cells[i].at(lo)];
                if (pick == 0) {
                    all[kept++] = i;
                    pick = static_cast<int>(kept);
                } else if (size_t& old = all[static_cast<size_t>(pick - 1)]; (old & 7) != 0 && loadOf(*f.next[i]) < loadOf(*f.next[old]))
                    old = i;
            }
            all.resize(kept);
            if (all.size() > f.cap) all.resize(f.cap);
            std::sort(all.begin(), all.end());
            keepOnly(f, all);
        }

        // at a layer: the paths become segments, and some of the states go to the archive
        void passLayer(Worker& w) {
            Flood& f = w.flood();
            std::vector<SegPtr> segs(f.cur.size());
            for (size_t i = 0; i < f.cur.size(); ++i) {
                auto path = f.pathTo(i);
                segs[i] = std::make_shared<Seg>(std::move(path.first), std::move(path.second));
            }
            f.base = std::move(segs);
            f.hist.clear();
            f.trailHist = 0;
            offerBest(f);
            w.order.clear();
            for (size_t i = 0; i < f.cur.size(); ++i)
                if (f.cur[i]->away < awayTicks) w.order.push_back(i);
            size_t const adds = std::min(w.order.size(), kLayerAdds);
            std::lock_guard<std::mutex> lock(mx);
            for (size_t k = 0; k < adds; ++k) {
                size_t pick = k + w.random() % (w.order.size() - k);
                if (size_t const other = k + w.random() % (w.order.size() - k); loadOf(*f.cur[w.order[other]]) < loadOf(*f.cur[w.order[pick]])) pick = other;
                std::swap(w.order[k], w.order[pick]);
                store(static_cast<size_t>(f.tick / layerTicks), *f.cur[w.order[k]], f.base[w.order[k]], &w);
            }
        }

        // between two ticks: whose turn it is, both players at once or one planned first
        void takeTurns(Worker& w) {
            w.turn = w.bothSteps * kBothShare < w.pairSteps ? 1 : 0;
            int const best = bestTick.load(std::memory_order_relaxed);
            // the others got past the one that waited
            if (Flood& f = w.flood(); w.turn == 1 && best > f.bestThen && best > f.tick + layerTicks) f.active = false;
        }

        // runs the floods of one thread until the search stops
        void work(Worker& w) {
            while (!stopping()) {
                if (!w.flood().active || w.flood().parent == 0) takeTurns(w);
                Flood& f = w.flood();
                if (!f.active) begin(w);
                if (f.stage == Flood::Stage::Lead && f.parent == 0 && f.tick >= f.until) {
                    leadEnded(w);
                    continue;
                }
                for (; f.parent < f.cur.size(); ++f.parent) {
                    if (stopping()) return;
                    if (!expand(w)) {
                        f.active = false;
                        stop = true;
                        return;
                    }
                }
                if (f.stage == Flood::Stage::Lead && f.next.empty()) {
                    leadEnded(w);
                    continue;
                }
                if (f.next.empty()) {
                    if (f.inside != SIZE_MAX) offerBest(f, f.inside, nullptr, false);
                    learn(f);
                    f.active = false;
                    continue;
                }
                thin(w);
                std::swap(f.cur, f.next);
                f.next.clear();  // the children took the parents over
                f.hist.push_back(std::exchange(f.steps, {}));
                f.cells.clear();
                f.seen.clear();
                f.parent = 0;
                f.inside = SIZE_MAX;
                f.anyInside = false;
                ++f.tick;
                if (f.tick % layerTicks == 0) {
                    if (f.stage == Flood::Stage::Lead && bestTick.load(std::memory_order_relaxed) > f.stale) {
                        f.active = false;
                        continue;
                    }
                    noteTrail(w);
                    if (f.stage != Flood::Stage::Lead) passLayer(w);
                }
            }
        }

        void runWorker(Worker& w) {
            if (opt.threadInit) opt.threadInit();
            while (!stopping()) try {
                    work(w);
                } catch (std::bad_alloc const&) {
                    // the memory estimate was too low: start over with less
                    for (Flood& f : w.floods) f = Flood{};
                    std::lock_guard<std::mutex> lock(mx);
                    opt.memoryMb = std::max<size_t>(64, opt.memoryMb / 2);
                    trim();
                }
            stop = true;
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
        size_t const allowed = ticksWithinRules(inputs, m.rules, heldButtons(n.g), true, n.meters, n.g.tick);
        for (size_t i = 0; i < allowed; ++i) {
            uint8_t const b = inputs[i];
            noteTick(n.meters, n.g.tick, heldButtons(n.g), b, m.rules);
            float const speed = n.g.p1.playerSpeed;
            float const speed2 = n.g.p2.playerSpeed;
            PortalRule::Near before;
            m.portals.look(n.g, before);
            stepTick(n.g, b);
            if (n.g.died || (!n.g.completed && (m.lane.left(n.g) || m.tolls.missed(n.g) || m.portals.missed(n.g, before, m.opt.soloPortals) >= 0))) break;
            if (n.g.p1.playerSpeed != speed || (n.g.isDualMode && n.g.p2.playerSpeed != speed2)) {
                n.phaseBefore = std::exchange(n.phase, phaseOf(n.g));
            }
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

    void ArchiveSearch::avoidTeleports(std::vector<std::array<float, 3>> teleports) { m_impl->closed = std::move(teleports); }

    ArchiveResult ArchiveSearch::run(double seconds, std::atomic<bool> const* cancel,
                                     std::function<void(ArchiveResult const&)> const& progress, int stopTick,
                                     long long maxSteps) {
        Impl& m = *m_impl;
        auto const t0 = Clock::now();
        auto const cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
        if (m.workers.size() > 1) g_spillEnabled.store(true, std::memory_order_relaxed);
        m.stepLimit = maxSteps > 0 ? m.steps.load() + maxSteps : 0;
        m.tickLimit = stopTick > 0 ? stopTick - m.start.tick : 0;
        m.stop = m.won || cancelled();
        std::vector<Thread> threads;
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

    std::vector<int> ArchiveSearch::openPhases() const {
        Impl const& m = *m_impl;
        std::lock_guard<std::mutex> lock(m.mx);
        int const wall = static_cast<int>(m.layers.size()) - 1;
        std::vector<int> out;
        for (auto const& [phase, f] : m.fronts)
            if (phase != 0 && !f.over && f.layer >= wall - Impl::kPhaseLayers) out.push_back(f.layer);
        std::sort(out.rbegin(), out.rend());
        return out;
    }

    std::vector<std::vector<uint8_t>> ArchiveSearch::routes(size_t max) const {
        Impl const& m = *m_impl;
        std::lock_guard<std::mutex> lock(m.mx);
        std::vector<std::vector<uint8_t>> out;
        std::unordered_set<Seg const*> covered;  // states on the way of a route already taken
        auto take = [&](Stored const& s) {
            out.push_back(inputsOf(s.seg.get()));
            for (Seg const* up = s.seg.get(); up && covered.insert(up).second;) up = up->up.get();
        };
        // the furthest first, then one of each phase still being followed
        if (max > 0 && m.layers.size() > 1 && !m.layers.back().empty()) take(m.layers.back().front());
        for (auto const& [phase, f] : m.fronts) {
            if (out.size() >= max) break;
            if (phase == 0 || f.over || f.layer + Impl::kPhaseLayers < static_cast<int>(m.layers.size())) continue;
            for (Stored const& s : m.layers[static_cast<size_t>(f.layer)])
                if (s.node.phase == phase && !covered.count(s.seg.get())) {
                    take(s);
                    break;
                }
        }
        for (size_t l = m.layers.size(); l-- > 1 && out.size() < max;)
            for (Stored const& s : m.layers[l]) {
                if (out.size() >= max) break;
                if (covered.count(s.seg.get())) continue;
                take(s);
            }
        return out;
    }

}
