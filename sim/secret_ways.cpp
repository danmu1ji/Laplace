// Find secret ways, for the creator of a level: detours from a finished route that skip its portals or go outside of the
// level. Each one is listed only when the search gets it back on the way, or through the level, alive.

#include "search_internal.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace ap::sim {

    namespace {
        using search_impl::PortalRule;
        using search_impl::StructureMap;

        constexpr double kOutsideSeconds = 0.25;  // shorter than that outside is only a wide turn
        constexpr double kBackSeconds = 0.1;      // as long in the state of the route: back on the way
        constexpr double kAliveSeconds = 1.0;     // and that long alive after it
        constexpr double kTrySeconds = 2.0;       // alive for that long outside of the way: worth the real search
        constexpr double kFollowSeconds = 8.0;    // the sweep goes along for that long
        constexpr float kBackHeight = 45.f;
        constexpr float kColumn = 30.f;
        constexpr float kSameGate = 22.f;

        struct Detector {
            World const& w;
            PortalRule rule;
            StructureMap structure;

            explicit Detector(World const& world) : w(world) {
                rule.build(w);
                structure.build(w);
                structure.buildIntent(w);
            }

            double percent(float x) const {
                return w.length > 0.f ? std::clamp(100.0 * static_cast<double>(x) / static_cast<double>(w.length), 0.0, 100.0) : 0.0;
            }

            bool outside(Game& g) const {
                auto beyond = [&](Player const& p) {
                    if (!structure.beyondEverything(p)) return false;
                    if (!g.trig.on) return true;
                    // moved objects are not in the map: further out than the player they are still level
                    long const c = static_cast<long>(std::floor((p.x - structure.x0) / kColumn));
                    bool const above = p.y > structure.intentHi[static_cast<size_t>(c)];
                    return !trigMovedGameplayIn(g, p.x - 150.f, p.x + 150.f, above ? p.y : -1e6f, above ? 1e6f : p.y);
                };
                return beyond(g.p1) || (g.isDualMode && beyond(g.p2));
            }

            int atLeast() const { return static_cast<int>(kOutsideSeconds * w.tps); }
        };

        int kindOf(Obj const& o) { return o.isSpeedPortal() ? 1 : o.type == NormalGravityPortal || o.type == InverseGravityPortal ? 2 : 0; }

        // what only portals change, and the button-made gravity
        unsigned formOf(Game const& g) {
            auto one = [](Player const& p) {
                return static_cast<unsigned>(search_impl::modeBitOf(p)) | (p.isUpsideDown ? 256u : 0u) | (p.vehicleSize < 1.f ? 512u : 0u) | (p.isGoingLeft ? 1024u : 0u) |
                       (p.isSideways ? 2048u : 0u) | (static_cast<unsigned>(std::lround(p.playerSpeed * 10.f)) << 12);
            };
            return g.isDualMode ? one(g.p1) * 65599u + one(g.p2) + 1u : one(g.p1);
        }

        // the route the detours start from, which shows what belongs to the way
        struct Way {
            struct Spot {
                float x, y, y2;
                unsigned form;
                bool outside;
            };
            std::vector<Spot> spots;                       // after each tick
            std::vector<std::vector<int>> columns;         // ticks by x
            std::vector<int> gates;                        // taken portals, sorted
            Detector const& detector;

            Way(Detector const& d, Game g, std::vector<uint8_t> const& inputs) : detector(d) {
                for (size_t t = 0; t < inputs.size() && !g.died && !g.completed; ++t) {
                    stepTick(g, inputs[t]);
                    size_t const c = columnOf(g.p1.x);
                    if (columns.size() <= c) columns.resize(c + 1);
                    columns[c].push_back(static_cast<int>(t));
                    spots.push_back({g.p1.x, g.p1.y, g.isDualMode ? g.p2.y : 0.f, formOf(g), detector.outside(g)});
                }
                for (auto const& [x, i] : detector.rule.fixed)
                    if (search_impl::portalTakenBy(g, i)) gates.push_back(i);
                for (int const i : detector.rule.moving)
                    if (search_impl::portalTakenBy(g, i)) gates.push_back(i);
                std::sort(gates.begin(), gates.end());
            }

            static size_t columnOf(float x) { return static_cast<size_t>(std::max(0.f, x) / kColumn); }

            // the portal the route took there, -1: it is not on the way
            int gateOf(int portal) const {
                if (std::binary_search(gates.begin(), gates.end(), portal)) return portal;
                Obj const& o = detector.w.objs[static_cast<size_t>(portal)];
                if (o.movable) return -1;
                for (int const i : gates) {
                    Obj const& other = detector.w.objs[static_cast<size_t>(i)];
                    if (!other.movable && kindOf(other) == kindOf(o) && std::fabs(other.rect.midX() - o.rect.midX()) <= kSameGate) return i;
                }
                return -1;
            }

            template <class F>
            bool anyAt(float x, F&& f) const {
                size_t const c = columnOf(x);
                return c < columns.size() && std::any_of(columns[c].begin(), columns[c].end(), [&](int t) { return f(spots[static_cast<size_t>(t)]); });
            }
            bool outsideAt(float x) const {
                return anyAt(x, [](Spot const& s) { return s.outside; });
            }
            bool isOn(Game const& g) const {
                unsigned const form = formOf(g);
                return anyAt(g.p1.x, [&](Spot const& s) {
                    return s.form == form && std::fabs(s.y - g.p1.y) <= kBackHeight && (!g.isDualMode || std::fabs(s.y2 - g.p2.y) <= kBackHeight);
                });
            }
        };

        // a detour still alive a while after it left the way
        struct Exit {
            int key = 0;  // gate left out first, or below 0 a place outside
            Game game;
            std::vector<uint8_t> inputs;  // from the start
            float y = 0.f;
        };

        // Follows the route tick by tick with a layer of states that left it by other clicks. Those that go past a portal of
        // the route or outside of the level stay in it with a share of their own, until they are back or dead.
        class Sweep {
        public:
            static constexpr size_t kExits = 4;  // tries for one place
            static constexpr int kOnWay = std::numeric_limits<int>::min();

            Sweep(Way const& way, Game const& start, std::vector<uint8_t> const& route, SwiftRules const& rules, size_t width, uint64_t salt)
                : m_way(way), m_d(way.detector), m_start(start), m_route(route), m_rules(rules), m_width(width), m_salt(salt),
                  m_stride(std::max(1, static_cast<int>(std::lround(way.detector.w.tps / 60.0)))) {}

            // `done(key)`: nothing more wanted there; `back(key, inputs)`: a detour is back on the way or through the level;
            // `go(tick)`: false stops. Returns detours that lived on without getting back.
            template <class Done, class Back, class Go>
            std::vector<Exit> run(Done&& done, Back&& back, Go&& go) {
                Game on = m_start;
                PressMeters meters{};
                for (size_t t = 0; t < m_way.spots.size(); ++t) {
                    if (t % 64 == 0 && !go(static_cast<int>(t))) break;
                    if (t % static_cast<size_t>(m_stride) == 0) {
                        reduce(on);
                        branch(on, meters);
                    }
                    size_t out = 0;
                    for (size_t i = 0; i < m_layer.size(); ++i) {
                        if (!advance(m_layer[i], done, back)) continue;
                        if (out != i) std::swap(m_layer[out], m_layer[i]);
                        ++out;
                    }
                    m_layer.resize(out);
                    noteTick(meters, on.tick, search_impl::heldButtons(on), m_route[t], m_rules);
                    stepTick(on, m_route[t]);
                }
                return std::move(m_exits);
            }

            long steps = 0;

        private:
            struct State {
                Game game;
                PressMeters meters;
                int log = -1;
                int key = kOnWay;
                int left = 0;  // tick it left the way
                int outside = 0;
                int on = 0;    // ticks back on the way
                uint8_t buttons = 0;
            };
            // a change of buttons, `from` -1: on the route before it
            struct Change {
                int from;
                int tick;
                uint8_t buttons;
            };

            bool change(State& s, uint8_t buttons) {
                uint8_t const held = search_impl::heldButtons(s.game);
                for (int p = 0; p < 2; ++p)
                    if ((buttons >> p & 1) && !(held >> p & 1) && !s.meters[static_cast<size_t>(p)].allows(s.game.tick, 1, false, m_rules)) return false;
                m_log.push_back({s.log, s.game.tick - m_start.tick, buttons});
                s.log = static_cast<int>(m_log.size()) - 1;
                s.buttons = buttons;
                return true;
            }

            void branch(Game const& on, PressMeters const& meters) {
                auto others = [&](Game const& g, uint8_t buttons, auto&& add) {
                    int const last = g.isDualMode && g.twoPlayerMode ? 3 : 1;
                    for (int flip = 1; flip <= last; ++flip) add(static_cast<uint8_t>(buttons ^ flip));
                };
                size_t const n = m_layer.size();
                for (size_t i = 0; i < n; ++i)
                    others(m_layer[i].game, m_layer[i].buttons, [&](uint8_t b) {
                        State next = m_layer[i];
                        if (change(next, b)) m_layer.push_back(std::move(next));
                    });
                uint8_t const held = search_impl::heldButtons(on);
                auto seed = [&](uint8_t b) {
                    State next{.game = on, .meters = meters, .buttons = held};
                    if (change(next, b)) m_layer.push_back(std::move(next));
                };
                seed(held);
                others(on, held, seed);
            }

            template <class Done, class Back>
            bool advance(State& s, Done&& done, Back&& back) {
                Game& g = s.game;
                PortalRule::Near before;
                m_d.rule.look(g, before);
                noteTick(s.meters, g.tick, search_impl::heldButtons(g), s.buttons, m_rules);
                stepTick(g, s.buttons);
                ++steps;
                if (g.died) return false;
                if (s.key != kOnWay) {
                    if (done(s.key)) return false;
                    return follow(s, back);
                }
                if (g.completed) return false;
                auto leave = [&](int key) {
                    s.key = key;
                    s.left = g.tick;
                    return !done(key);
                };
                if (int const i = m_d.rule.missed(g, before); i >= 0)
                    if (int const gate = m_way.gateOf(i); gate >= 0) return leave(gate);
                s.outside = m_d.outside(g) && !m_way.outsideAt(g.p1.x) ? s.outside + 1 : 0;
                return s.outside < m_d.atLeast() || leave(-1 - static_cast<int>(Way::columnOf(g.p1.x) / 20));
            }

            // a state that left the way
            template <class Back>
            bool follow(State& s, Back&& back) {
                Game& g = s.game;
                double const tps = m_d.w.tps;
                if (s.on >= static_cast<int>(kBackSeconds * tps) || m_way.isOn(g)) ++s.on;
                else s.on = 0;
                if (g.completed || s.on > static_cast<int>((kBackSeconds + kAliveSeconds) * tps) + 1) {
                    back(s.key, inputsOf(s));
                    return false;
                }
                int const age = g.tick - s.left;
                if (age == static_cast<int>(kTrySeconds * tps) && s.on == 0) {
                    size_t same = 0;
                    for (Exit const& e : m_exits) same += e.key == s.key ? (std::fabs(e.y - g.p1.y) < kColumn ? kExits : 1) : 0;
                    if (same < kExits) m_exits.push_back({s.key, g, inputsOf(s), g.p1.y});
                }
                return s.on > 0 || age < static_cast<int>(kFollowSeconds * tps);
            }

            std::vector<uint8_t> inputsOf(State const& s) const {
                std::vector<Change> changes;
                for (int i = s.log; i >= 0; i = m_log[static_cast<size_t>(i)].from) changes.push_back(m_log[static_cast<size_t>(i)]);
                std::vector<uint8_t> inputs(m_route.begin(), m_route.begin() + changes.back().tick);
                for (size_t i = changes.size(); i-- > 0;)
                    inputs.resize(static_cast<size_t>(i > 0 ? changes[i - 1].tick : s.game.tick - m_start.tick), changes[i].buttons);
                return inputs;
            }

            // one state of each kind, and no more than the width, spread over the heights; a quarter of it for each place left at
            void reduce(Game const& on) {
                auto keyOf = [](Game const& g, double scaleX) {
                    auto cell = [](double v, double size) { return static_cast<uint64_t>(std::llround(v / size)); };
                    uint64_t h = formOf(g) * 4u + search_impl::heldButtons(g);
                    for (uint64_t v : {cell(g.p1.x, scaleX), cell(g.p1.y, 3.0), cell(g.p1.yVelocity, 1.0), cell(g.isDualMode ? g.p2.y : 0.0, 3.0),
                                       cell(g.isDualMode ? g.p2.yVelocity : 0.0, 1.0), static_cast<uint64_t>(g.p1.isOnGround) + 2u * static_cast<uint64_t>(g.p1.isDashing)})
                        h = KeyHash::splitmix(h ^ v);
                    return h;
                };
                auto ofKey = [](uint64_t h, int key) { return key == kOnWay ? h : KeyHash::splitmix(h + static_cast<uint32_t>(key)); };
                m_seen.clear();
                m_seen.insert(keyOf(on, 6.0));
                std::erase_if(m_layer, [&](State const& s) { return !m_seen.insert(ofKey(keyOf(s.game, 6.0), s.key)).second; });
                if (m_layer.size() <= m_width / 4) return;
                struct Rank {
                    uint64_t cell;
                    uint64_t order;
                    size_t at;
                    size_t place;
                };
                std::vector<Rank> ranks;
                for (size_t i = 0; i < m_layer.size(); ++i) {
                    Game const& g = m_layer[i].game;
                    uint64_t const cell = formOf(g) * 1000003ull + Way::columnOf(g.p1.y) * 4099ull + (g.isDualMode ? Way::columnOf(g.p2.y) : 0u);
                    ranks.push_back({ofKey(cell, m_layer[i].key), KeyHash::splitmix(keyOf(g, 6.0) ^ m_salt), i, 0});
                }
                std::sort(ranks.begin(), ranks.end(), [](Rank const& a, Rank const& b) { return std::tie(a.cell, a.order, a.at) < std::tie(b.cell, b.order, b.at); });
                for (size_t i = 1; i < ranks.size(); ++i) ranks[i].place = ranks[i].cell == ranks[i - 1].cell ? ranks[i - 1].place + 1 : 0;
                std::sort(ranks.begin(), ranks.end(), [](Rank const& a, Rank const& b) { return std::tie(a.place, a.order, a.at) < std::tie(b.place, b.order, b.at); });
                m_taken.clear();
                std::erase_if(ranks, [&](Rank const& r) {
                    int const key = m_layer[r.at].key;
                    return m_taken[key]++ >= (key == kOnWay ? m_width : m_width / 4);
                });
                std::sort(ranks.begin(), ranks.end(), [](Rank const& a, Rank const& b) { return a.at < b.at; });
                for (size_t i = 0; i < ranks.size(); ++i)
                    if (ranks[i].at != i) std::swap(m_layer[i], m_layer[ranks[i].at]);
                m_layer.resize(ranks.size());
            }

            Way const& m_way;
            Detector const& m_d;
            Game const& m_start;
            std::vector<uint8_t> const& m_route;
            SwiftRules const& m_rules;
            size_t m_width;
            uint64_t m_salt;
            int m_stride;
            std::vector<State> m_layer;
            std::vector<Change> m_log;
            std::vector<Exit> m_exits;
            std::unordered_set<uint64_t> m_seen;
            std::unordered_map<int, size_t> m_taken;  // by key
        };

        // The part of a route outside of the way: from the first thing it leaves out to where it is back in the state of the
        // way and stays alive. False when it never gets there.
        bool measure(Way const& way, Game g, std::vector<uint8_t> const& inputs, size_t from, SecretWay& out) {
            Detector const& d = way.detector;
            int const back = std::max(1, static_cast<int>(kBackSeconds * d.w.tps));
            int const alive = static_cast<int>(kAliveSeconds * d.w.tps);
            for (size_t t = 0; t < from; ++t) stepTick(g, inputs[t]);
            out = {};
            bool left = false;
            int outsideFor = 0;
            int onFor = 0;
            std::vector<int> gates;
            PortalRule::Near before;
            for (size_t t = from; t < inputs.size(); ++t) {
                d.rule.look(g, before);
                float const x = g.p1.x;
                stepTick(g, inputs[t]);
                if (g.died) return false;
                auto leaves = [&](int tick, float at) {
                    if (!left) {
                        out.fromTick = tick;
                        out.from = d.percent(at);
                    }
                    left = true;
                    onFor = 0;
                };
                if (g.completed) {
                    if (left && onFor == 0) {
                        out.toTick = static_cast<int>(t);
                        out.to = 100.0;
                    }
                    return left;
                }
                if (int const i = d.rule.missed(g, before); i >= 0)
                    if (int const gate = way.gateOf(i); gate >= 0 && std::find(gates.begin(), gates.end(), gate) == gates.end()) {
                        gates.push_back(gate);
                        ++out.portals;
                        leaves(static_cast<int>(t), x);
                    }
                outsideFor = d.outside(g) && !way.outsideAt(g.p1.x) ? outsideFor + 1 : 0;
                if (outsideFor >= d.atLeast()) {
                    out.outside = true;
                    leaves(static_cast<int>(t) - outsideFor + 1, x);
                }
                if (!left) continue;
                if (onFor >= back) {
                    if (++onFor >= back + alive) return true;
                } else if (outsideFor == 0 && way.isOn(g)) {
                    if (onFor++ == 0) {
                        out.toTick = static_cast<int>(t);
                        out.to = std::max(out.from, d.percent(g.p1.x));
                    }
                } else
                    onFor = 0;
            }
            return false;
        }

        bool lasting(SecretWay const& a, SecretWay const& b) { return a.fromTick != b.fromTick ? a.fromTick < b.fromTick : a.toTick < b.toTick; }
    }

    std::vector<SecretWay> findSecretWays(Game const& start, std::vector<uint8_t> const& inputs) {
        std::vector<SecretWay> out;
        if (!start.world || start.world->platformer) return out;
        Detector const d(*start.world);
        int const join = static_cast<int>(1.5 * d.w.tps);  // ticks back on the way that still belong to the same part
        auto note = [&](int tick0, double at0, int tick, double at) -> SecretWay& {
            if (out.empty() || tick0 - out.back().toTick > join) out.push_back({tick0, tick, at0, at, 0, false, {}});
            out.back().toTick = tick;
            out.back().to = std::max(out.back().to, at);
            return out.back();
        };

        Game g = start;
        PortalRule::Near before;
        std::vector<int> seen;
        int outSince = -1;
        double outFrom = 0.0;
        for (size_t t = 0; t < inputs.size() && !g.died && !g.completed; ++t) {
            d.rule.look(g, before);
            stepTick(g, inputs[t]);
            if (g.died || g.completed) break;
            int const tick = static_cast<int>(t);
            double const at = d.percent(g.p1.x);
            bool const outside = d.outside(g);
            if (!outside) outSince = -1;
            else if (outSince < 0) {
                outSince = tick;
                outFrom = at;
            }
            if (outside && tick - outSince >= d.atLeast()) note(outSince, outFrom, tick, at).outside = true;
            if (int const i = d.rule.missed(g, before); i >= 0 && std::find(seen.begin(), seen.end(), i) == seen.end()) {
                seen.push_back(i);
                ++note(tick, at, tick, at).portals;
            }
        }
        return out;
    }

    std::vector<SecretWay> searchSecretWays(Game const& start, std::vector<uint8_t> const& route, SearchOptions const& opt,
                                            std::atomic<bool> const* cancel, std::function<void(int, int)> const& progress) {
        std::vector<SecretWay> out = findSecretWays(start, route);
        if (!start.world || start.world->platformer) return out;
        auto const began = std::chrono::steady_clock::now();
        auto left = [&] { return opt.timeLimit > 0 ? opt.timeLimit - std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count() : 1e9; };
        auto stopped = [&] { return (cancel && cancel->load(std::memory_order_relaxed)) || left() <= 0; };

        double const tps = search_impl::searchTps(start, opt);
        SwiftRules const rules = swiftRulesOf(opt, tps);
        Detector const d(*start.world);
        Way const way(d, start, route);
        if (way.spots.empty()) return out;

        SearchOptions proof = opt;
        proof.antiSecretWay = false;
        proof.portalDebt = proof.flyExitTries = proof.archive = false;
        proof.preferFewInputs = proof.centerClicks = proof.humanClicks = false;
        proof.onRoute = nullptr;
        proof.onPrefix = nullptr;
        std::vector<int> proven;
        auto known = [&](int key) { return std::find(proven.begin(), proven.end(), key) != proven.end(); };
        // plays it from the start: that it is alive, back and within the click limits is checked here for every way
        auto accept = [&](int key, std::vector<uint8_t> inputs) {
            size_t const same = static_cast<size_t>(std::mismatch(route.begin(), route.end(), inputs.begin(), inputs.end()).first - route.begin());
            SecretWay found;
            if (!measure(way, start, inputs, same, found)) return false;
            if (ticksWithinRules(inputs, rules, search_impl::heldButtons(start), true, {}, start.tick) != inputs.size()) return false;
            found.inputs = std::move(inputs);
            proven.push_back(key);
            out.push_back(std::move(found));
            return true;
        };
        // the real search goes on from the exit, further each time, until the detour is back or ends the level
        auto prove = [&](Exit const& e) {
            proof.priorInputs = e.inputs;
            int const whole = static_cast<int>(way.spots.size());
            for (int horizon = static_cast<int>(4.0 * tps);; horizon *= 2) {
                if (stopped()) return false;
                bool const last = horizon >= 2 * whole;
                proof.horizonTicks = last ? 0 : horizon;
                proof.maxTicks = 300L * horizon;
                proof.timeLimit = opt.timeLimit > 0 ? std::max(0.01, left()) : 0.0;
                SearchResult const r = searchPath(e.game, proof, cancel);
                if (std::getenv("SW_DEBUG")) std::fprintf(stderr, "  exit key %d tick %d x %.0f (%.1f%%) y %.0f type %d: horizon %d %s, %zu ticks, %s, %ld steps\n", e.key, e.game.tick, e.game.p1.x, d.percent(e.game.p1.x), e.y, e.key >= 0 ? d.w.objs[static_cast<size_t>(e.key)].type : -1, proof.horizonTicks, r.success ? "ok" : "fail", r.inputs.size(), r.why.c_str(), r.stats.ticksSimulated);
                if (!r.success) return false;
                std::vector<uint8_t> inputs = e.inputs;
                inputs.insert(inputs.end(), r.inputs.begin(), r.inputs.end());
                if (accept(e.key, std::move(inputs))) return true;
                if (last || static_cast<int>(r.inputs.size()) < horizon) return false;
            }
        };

        constexpr std::array<size_t, 2> kWidths{192, 768};
        for (size_t pass = 0; pass < kWidths.size() && !stopped(); ++pass) {
            int const base = static_cast<int>(pass * 100 / kWidths.size());
            auto report = [&](size_t done, size_t of, int share) {
                if (progress) progress(base + static_cast<int>((done * 25 / std::max<size_t>(1, of)) + static_cast<size_t>(share)), kSecretWays);
            };
            Sweep sweep(way, start, route, rules, kWidths[pass], KeyHash::splitmix(pass));
            std::vector<Exit> const exits = sweep.run(known, accept, [&](int tick) {
                report(static_cast<size_t>(tick), way.spots.size(), 0);
                return !stopped();
            });
            if (std::getenv("SW_DEBUG")) std::fprintf(stderr, "sweep %zu: %ld steps, %zu exits, %zu proven, left %.2f\n", pass, sweep.steps, exits.size(), proven.size(), -left());
            for (size_t i = 0; i < exits.size() && !stopped(); ++i) {
                report(i, exits.size(), 25);
                if (!known(exits[i].key)) prove(exits[i]);
            }
            if (std::getenv("SW_DEBUG")) std::fprintf(stderr, "proofs %zu: %zu proven, left %.2f\n", pass, proven.size(), -left());
        }
        std::stable_sort(out.begin(), out.end(), lasting);
        return out;
    }

    std::string secretWayText(SecretWay const& way) {
        char text[96];
        std::snprintf(text, sizeof text, way.to - way.from < 0.05 ? "%.1f%%" : "%.1f-%.1f%%", way.from, way.to);
        std::string out = text;
        if (way.portals > 0) out += ": " + std::to_string(way.portals) + (way.portals == 1 ? " portal skipped" : " portals skipped");
        if (way.outside) out += way.portals > 0 ? ", outside the level" : ": outside the level";
        return out;
    }

}
