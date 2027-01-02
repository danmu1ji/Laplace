// Find secret ways, for the creator of a level: detours from a finished route that skip its portals or go outside of the
// level. Each one is listed only when the search gets it back on the way, or through the level, alive.

#include "search_internal.hpp"
#include "thread.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <thread>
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
        constexpr size_t kTries = 4;              // searches for one place
        constexpr double kTrySeconds = 2.0;       // alive for that long outside of the way: worth the real search
        constexpr double kFollowSeconds = 8.0;    // the sweep goes along for that long
        constexpr double kStretchSeconds = 20.0;  // the route is swept in parts of this length
        constexpr double kStraySeconds = 3.0;     // next to the route for that long past the end of its part
        constexpr float kBackHeight = 45.f;
        constexpr float kColumn = 30.f;
        constexpr float kSameGate = 22.f;

        struct Detector {
            World const& w;
            PortalRule rule;
            StructureMap structure;
            std::vector<int> movable;  // of the structure

            explicit Detector(World const& world) : w(world) {
                rule.build(w);
                structure.build(w);
                structure.buildIntent(w);
                for (size_t i = 0; i < w.objs.size(); ++i)
                    if (Obj const& o = w.objs[i]; o.movable && (o.type == Solid || o.type == Hazard || o.type == Slope)) movable.push_back(static_cast<int>(i));
            }

            double percent(float x) const {
                return w.length > 0.f ? std::clamp(100.0 * static_cast<double>(x) / static_cast<double>(w.length), 0.0, 100.0) : 0.0;
            }

            // the map of the structure is made before any trigger moves it
            bool asBuilt(Game& g, Player const& p) const {
                constexpr float kAround = 150.f;
                constexpr float kAbove = 300.f;
                float const x0 = p.x - kAround, x1 = p.x + kAround, y0 = p.y - kAbove, y1 = p.y + kAbove;
                constexpr float kMoved = 3.f;
                if (!trigMovedGameplayIn(g, x0, x1, y0, y1)) return true;
                return std::none_of(movable.begin(), movable.end(), [&](int i) {
                    Rect const& was = w.objs[static_cast<size_t>(i)].rect;
                    Rect const now = trigRectCached(g, i);
                    auto const close = [&](Rect const& r) { return r.maxX() > x0 && r.x < x1 && r.maxY() > y0 && r.y < y1; };
                    return (close(was) || close(now)) && (std::fabs(now.midX() - was.midX()) > kMoved || std::fabs(now.midY() - was.midY()) > kMoved) && !g.obj(i).disabled();
                });
            }

            bool beyond(Game const& g) const { return structure.beyondEverything(g.p1) || (g.isDualMode && structure.beyondEverything(g.p2)); }
            bool asBuilt(Game& g) const {
                return (!structure.beyondEverything(g.p1) || asBuilt(g, g.p1)) && (!g.isDualMode || !structure.beyondEverything(g.p2) || asBuilt(g, g.p2));
            }

            int atLeast() const { return std::max(1, static_cast<int>(kOutsideSeconds * w.tps)); }
        };

        // how long the players have been outside of the level without a break
        struct Stay {
            int ticks = 0;
            bool now = false;
            // true once it is long enough; objects that moved are looked at only now and then, that takes longer.
            // `counts`: false where the route is outside as well, that is no time of a detour and no end of its stay either
            bool step(Detector const& d, Game& g, bool counts = true) {
                bool const out = d.beyond(g);
                now = out && counts;
                if (!out) ticks = 0;
                if (now && ++ticks % d.atLeast() == 0 && g.trig.on && !d.asBuilt(g)) {
                    ticks = 0;
                    now = false;
                }
                return now && ticks >= d.atLeast();
            }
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
            std::vector<std::pair<int, int>> gates;        // taken portals and when, sorted
            std::vector<Game> stretches;                   // the state at the start of each
            size_t stretch;                                // ticks
            Detector const& detector;

            Way(Detector const& d, Game g, std::vector<uint8_t> const& inputs)
                : stretch(static_cast<size_t>(std::max(1.0, kStretchSeconds * d.w.tps))), detector(d) {
                for (size_t t = 0; t < inputs.size() && !g.died && !g.completed; ++t) {
                    if (t % stretch == 0) stretches.push_back(g);
                    stepTick(g, inputs[t]);
                    size_t const c = columnOf(g.p1.x);
                    if (columns.size() <= c) columns.resize(c + 1);
                    columns[c].push_back(static_cast<int>(t));
                    spots.push_back({g.p1.x, g.p1.y, g.isDualMode ? g.p2.y : 0.f, formOf(g), detector.beyond(g)});
                    if (t % 8 == 0) noteGates(g, static_cast<int>(t));
                }
                std::sort(gates.begin(), gates.end());
                gates.erase(std::unique(gates.begin(), gates.end(), [](auto const& a, auto const& b) { return a.first == b.first; }), gates.end());
            }

            // the game forgets what was taken once it is far behind
            void noteGates(Game const& g, int tick) {
                auto const& fixed = detector.rule.fixed;
                std::vector<int> moved;
                for (Player const* p : {&g.p1, &g.p2}) {
                    if (p == &g.p2 && !g.isDualMode) break;
                    for (auto it = std::lower_bound(fixed.begin(), fixed.end(), std::make_pair(p->x - 150.f, -1)); it != fixed.end() && it->first < p->x + 150.f; ++it)
                        if (search_impl::portalTakenBy(g, it->second)) gates.emplace_back(it->second, tick);
                    detector.rule.moving.find(g, p->x - 150.f, p->x + 150.f, moved);
                    for (int const i : moved)
                        if (search_impl::portalTakenBy(g, i)) gates.emplace_back(i, tick);
                }
            }

            static size_t columnOf(float x) { return static_cast<size_t>(std::max(0.f, x) / kColumn); }

            // the portal the route took there, -1: it is not on the way
            int gateOf(int portal) const {
                if (auto const it = std::lower_bound(gates.begin(), gates.end(), std::make_pair(portal, 0)); it != gates.end() && it->first == portal) return portal;
                Obj const& o = detector.w.objs[static_cast<size_t>(portal)];
                if (o.movable) return -1;
                for (auto const& [i, tick] : gates) {
                    Obj const& other = detector.w.objs[static_cast<size_t>(i)];
                    if (!other.movable && kindOf(other) == kindOf(o) && std::fabs(other.rect.midX() - o.rect.midX()) <= kSameGate) return i;
                }
                return -1;
            }
            int takenAt(int gate) const { return std::lower_bound(gates.begin(), gates.end(), std::make_pair(gate, 0))->second; }

            template <class F>
            bool anyAt(float x, F&& f) const {
                size_t const c = columnOf(x);
                return c < columns.size() && std::any_of(columns[c].begin(), columns[c].end(), [&](int t) { return f(t, spots[static_cast<size_t>(t)]); });
            }
            bool outsideAt(float x) const {
                return anyAt(x, [](int, Spot const& s) { return s.outside; });
            }
            // in the state of the route, at a place it came by after the tick `after`
            bool isOn(Game const& g, int after) const {
                unsigned const form = formOf(g);
                return anyAt(g.p1.x, [&](int t, Spot const& s) {
                    return t >= after && s.form == form && std::fabs(s.y - g.p1.y) <= kBackHeight && (!g.isDualMode || std::fabs(s.y2 - g.p2.y) <= kBackHeight);
                });
            }
        };

        // Tells a detour from the route. The sweep and the check of what it found both go by this one.
        struct Detour {
            Stay outside;
            int first = 0;      // when and where it went outside last
            float firstX = 0.f;
            int on = 0;         // ticks back on the way
            int after = 0;      // what the route did before that does not count as back, see Way::isOn
            bool left = false;  // the way, at least once

            // after each tick, `gate`: the one it has just left out or -1. True when it leaves the way with this tick.
            bool step(Way const& way, Game& g, int gate) {
                bool const was = outside.ticks > 0;
                bool const out = outside.step(way.detector, g, !way.outsideAt(g.p1.x));
                if (!was && outside.ticks > 0) {
                    first = g.tick;
                    firstX = g.p1.x;
                }
                if (gate >= 0) after = std::max(after, way.takenAt(gate));
                if (out || gate >= 0) {
                    left = true;
                    on = 0;
                    return true;
                }
                if (!left) return false;
                on = on >= backTicks(way) || (!outside.now && way.isOn(g, after)) ? on + 1 : 0;
                return false;
            }
            bool isBack(Way const& way) const { return on >= backTicks(way) + static_cast<int>(kAliveSeconds * way.detector.w.tps); }
            static int backTicks(Way const& way) { return std::max(1, static_cast<int>(kBackSeconds * way.detector.w.tps)); }
        };

        // a detour still alive a while after it left the way
        struct Exit {
            int key = 0;  // gate left out first, or below 0 a place outside
            Game game;
            std::vector<uint8_t> inputs;  // from the start
            float y = 0.f;
        };

        struct Pass {
            size_t width;
            double rate;  // decisions a second
        };

        constexpr std::array<Pass, 2> kPasses{{{192, 60.0}, {384, 120.0}}};

        // Follows a stretch of the route tick by tick with a layer of states that left it by other clicks. Those that go past
        // a portal of the route or outside of the level stay in it with a share of their own, until they are back or dead.
        class Sweep {
        public:
            Sweep(Way const& way, std::vector<uint8_t> const& route, SwiftRules const& rules, int startTick, Pass const& pass, uint64_t salt)
                : m_way(way), m_d(way.detector), m_route(route), m_rules(rules), m_startTick(startTick), m_width(pass.width), m_salt(salt),
                  m_stride(std::max<size_t>(1, static_cast<size_t>(std::lround(way.detector.w.tps / pass.rate)))) {}

            // `done(key)`: nothing more wanted there; `back(key, inputs)`: a detour is back on the way or through the level;
            // `go(ticks)`: false stops. Returns detours that lived on without getting back.
            template <class Done, class Back, class Go>
            std::vector<Exit> run(size_t stretch, PressMeters meters, Done&& done, Back&& back, Go&& go) {
                Game on = m_way.stretches[stretch];
                size_t const first = stretch * m_way.stretch;
                size_t const last = std::min(first + m_way.stretch, m_way.spots.size());
                size_t const stray = last + static_cast<size_t>(kStraySeconds * m_d.w.tps);
                for (size_t t = first; t < last || !m_layer.empty(); ++t) {
                    if (t % 64 == 0 && !go(t)) break;
                    bool const seeds = t < last;
                    if (t % m_stride == 0) {
                        reduce(seeds ? &on : nullptr);
                        branch();
                        if (seeds) seed(on, meters);
                    }
                    std::erase_if(m_layer, [&](Slot& s) { return !advance(*s, done, back) || (t >= stray && s->key == kOnWay); });
                    if (seeds) {
                        noteTick(meters, on.tick, search_impl::heldButtons(on), m_route[t], m_rules);
                        stepTick(on, m_route[t]);
                    }
                }
                return std::move(m_exits);
            }

        private:
            static constexpr int kOnWay = std::numeric_limits<int>::min();

            struct State {
                Game game;
                PressMeters meters;
                int log = -1;
                int key = kOnWay;
                int left = 0;  // tick it left the way
                Detour detour;
                uint8_t buttons = 0;
            };
            using Slot = std::unique_ptr<State>;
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
                m_log.push_back({s.log, s.game.tick - m_startTick, buttons});
                s.log = static_cast<int>(m_log.size()) - 1;
                s.buttons = buttons;
                return true;
            }
            void add(State&& s, uint8_t buttons) {
                if (change(s, buttons)) m_layer.push_back(std::make_unique<State>(std::move(s)));
            }
            static int flips(Game const& g) { return g.isDualMode && g.twoPlayerMode ? 3 : 1; }

            void branch() {
                size_t const n = m_layer.size();
                for (size_t i = 0; i < n; ++i)
                    for (int flip = 1; flip <= flips(m_layer[i]->game); ++flip) {
                        State next = *m_layer[i];
                        add(std::move(next), static_cast<uint8_t>(m_layer[i]->buttons ^ flip));
                    }
            }
            void seed(Game const& on, PressMeters const& meters) {
                for (int flip = 0; flip <= flips(on); ++flip)
                    add({.game = on, .meters = meters}, static_cast<uint8_t>(search_impl::heldButtons(on) ^ flip));
            }

            template <class Done, class Back>
            bool advance(State& s, Done&& done, Back&& back) {
                Game& g = s.game;
                PortalRule::Near before;
                m_d.rule.look(g, before);
                noteTick(s.meters, g.tick, search_impl::heldButtons(g), s.buttons, m_rules);
                stepTick(g, s.buttons);
                if (g.died) return false;
                int gate = -1;
                if (!g.completed)
                    if (int const i = m_d.rule.missed(g, before); i >= 0) gate = m_way.gateOf(i);
                bool const leaves = !g.completed && s.detour.step(m_way, g, gate);
                if (s.key != kOnWay) return !done(s.key) && follow(s, back);
                if (g.completed) return false;
                if (!leaves) return true;
                s.key = gate >= 0 ? gate : -1 - static_cast<int>(Way::columnOf(g.p1.x) / 20);
                s.left = g.tick;
                return !done(s.key);
            }

            // a state that left the way
            template <class Back>
            bool follow(State& s, Back&& back) {
                Game& g = s.game;
                double const tps = m_d.w.tps;
                if (g.completed || s.detour.isBack(m_way)) {
                    if (++m_backs[s.key] <= 2 * kTries) back(s.key, inputsOf(s));
                    return false;
                }
                int const age = g.tick - s.left;
                if (age == static_cast<int>(kTrySeconds * tps) && s.detour.on == 0) {
                    size_t same = 0;
                    for (Exit const& e : m_exits) same += e.key == s.key ? (std::fabs(e.y - g.p1.y) < kColumn ? kTries : 1) : 0;
                    if (same < kTries) m_exits.push_back({s.key, g, inputsOf(s), g.p1.y});
                }
                return s.detour.on > 0 || age < static_cast<int>(kFollowSeconds * tps);
            }

            std::vector<uint8_t> inputsOf(State const& s) const {
                std::vector<Change> changes;
                for (int i = s.log; i >= 0; i = m_log[static_cast<size_t>(i)].from) changes.push_back(m_log[static_cast<size_t>(i)]);
                std::vector<uint8_t> inputs(m_route.begin(), m_route.begin() + changes.back().tick);
                for (size_t i = changes.size(); i-- > 0;)
                    inputs.resize(static_cast<size_t>(i > 0 ? changes[i - 1].tick : s.game.tick - m_startTick), changes[i].buttons);
                return inputs;
            }

            static uint64_t cellOf(Game const& g) {
                auto part = [](double v, double size) { return static_cast<uint64_t>(std::llround(v / size)); };
                uint64_t h = formOf(g) * 4u + search_impl::heldButtons(g);
                for (uint64_t v : {part(g.p1.x, 6.0), part(g.p1.y, 3.0), part(g.p1.yVelocity, 1.0), part(g.isDualMode ? g.p2.y : 0.0, 3.0),
                                   part(g.isDualMode ? g.p2.yVelocity : 0.0, 1.0), static_cast<uint64_t>(g.p1.isOnGround) + 2u * static_cast<uint64_t>(g.p1.isDashing)})
                    h = KeyHash::splitmix(h ^ v);
                return h;
            }

            // One state of each cell, and no more than the width; a quarter of it for each place left at. The forms take turns,
            // in each of them the heights, and there the speeds: a few that hold on to a form the route has lost, and the one
            // that dives early enough for a tunnel, stay in. A state like the one of the route itself is none of a detour.
            void reduce(Game const* on) {
                constexpr double kSpeedStep = 3.0;
                auto const mix = [](uint64_t h, uint64_t v) { return KeyHash::splitmix(h ^ v); };
                m_seen.clear();
                if (on) m_seen.insert(mix(cellOf(*on), static_cast<uint32_t>(kOnWay)));
                m_ranks.clear();
                for (size_t i = 0; i < m_layer.size(); ++i) {
                    Game const& g = m_layer[i]->game;
                    uint64_t const key = static_cast<uint32_t>(m_layer[i]->key);
                    uint64_t const cell = cellOf(g);
                    if (!m_seen.insert(mix(cell, key)).second) continue;
                    auto const speed = [](Player const& p) { return static_cast<uint64_t>(std::lround(p.yVelocity / kSpeedStep)); };
                    uint64_t const form = mix(KeyHash::splitmix(key), formOf(g));
                    uint64_t const height = mix(form, Way::columnOf(g.p1.y) * 4099ull + (g.isDualMode ? Way::columnOf(g.p2.y) : 0u));
                    m_ranks.push_back({{mix(height, speed(g.p1) * 4099ull + (g.isDualMode ? speed(g.p2) : 0u)), height, form}, KeyHash::splitmix(cell ^ m_salt), i, 0});
                }
                for (size_t k = 0; k < std::tuple_size_v<decltype(Rank::groups)>; ++k) {
                    std::sort(m_ranks.begin(), m_ranks.end(), [k](Rank const& a, Rank const& b) { return std::tie(a.groups[k], a.place, a.order, a.at) < std::tie(b.groups[k], b.place, b.order, b.at); });
                    for (size_t i = 0, n = 0; i < m_ranks.size(); ++i) {
                        n = i > 0 && m_ranks[i].groups[k] == m_ranks[i - 1].groups[k] ? n + 1 : 0;
                        m_ranks[i].place = n;
                    }
                }
                std::sort(m_ranks.begin(), m_ranks.end(), [](Rank const& a, Rank const& b) { return std::tie(a.place, a.order, a.at) < std::tie(b.place, b.order, b.at); });
                m_taken.clear();
                std::vector<Slot> kept;
                kept.reserve(4 * m_ranks.size() + 8);
                for (Rank const& r : m_ranks) {
                    int const key = m_layer[r.at]->key;
                    if (m_taken[key]++ < (key == kOnWay ? m_width : m_width / 4)) kept.push_back(std::move(m_layer[r.at]));
                }
                m_layer = std::move(kept);
            }

            struct Rank {
                std::array<uint64_t, 3> groups;  // speed, height, form
                uint64_t order;
                size_t at;
                size_t place;
            };

            Way const& m_way;
            Detector const& m_d;
            std::vector<uint8_t> const& m_route;
            SwiftRules const& m_rules;
            int m_startTick;
            size_t m_width;
            uint64_t m_salt;
            size_t m_stride;
            std::vector<Slot> m_layer;
            std::vector<Change> m_log;
            std::vector<Exit> m_exits;
            std::vector<Rank> m_ranks;
            std::unordered_set<uint64_t> m_seen;
            std::unordered_map<int, size_t> m_taken;  // by key
            std::unordered_map<int, size_t> m_backs;
        };

        // The part of a route outside of the way: from the first thing it leaves out to where it is back in the state of the
        // way and stays alive. False when it never gets there. `from`: ticks that are those of the route.
        bool measure(Way const& way, std::vector<uint8_t> const& inputs, size_t from, SecretWay& out) {
            Detector const& d = way.detector;
            size_t const part = std::min(from / way.stretch, way.stretches.size() - 1);
            Game g = way.stretches[part];
            for (size_t t = part * way.stretch; t < from; ++t) stepTick(g, inputs[t]);
            out = {};
            Detour detour;
            std::vector<int> gates;
            PortalRule::Near before;
            for (size_t t = from; t < inputs.size(); ++t) {
                d.rule.look(g, before);
                float const x = g.p1.x;
                int const tick = static_cast<int>(t);
                stepTick(g, inputs[t]);
                if (g.died) return false;
                if (g.completed) {
                    if (detour.left && detour.on == 0) {
                        out.toTick = tick;
                        out.to = 100.0;
                    }
                    return detour.left;
                }
                int const missed = d.rule.missed(g, before);
                int const gate = missed >= 0 ? way.gateOf(missed) : -1;
                bool const first = !detour.left;
                if (detour.step(way, g, gate)) {
                    if (gate >= 0 && std::find(gates.begin(), gates.end(), gate) == gates.end()) {
                        gates.push_back(gate);
                        ++out.portals;
                    }
                    bool const stays = detour.outside.now && detour.outside.ticks >= d.atLeast();
                    out.outside = out.outside || stays;
                    if (first) {
                        out.fromTick = stays ? tick - (g.tick - detour.first) : tick;
                        out.from = d.percent(stays ? detour.firstX : x);
                    }
                }
                if (detour.on == 1) {
                    out.toTick = tick;
                    out.to = std::max(out.from, d.percent(g.p1.x));
                }
                if (detour.isBack(way)) return out.toTick - out.fromTick >= Detour::backTicks(way);  // else the portal made no difference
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
        Stay outside;
        double outFrom = 0.0;
        for (size_t t = 0; t < inputs.size() && !g.died && !g.completed; ++t) {
            d.rule.look(g, before);
            stepTick(g, inputs[t]);
            if (g.died || g.completed) break;
            int const tick = static_cast<int>(t);
            double const at = d.percent(g.p1.x);
            bool const counts = outside.step(d, g);
            if (outside.ticks == 1) outFrom = at;
            if (counts) note(tick - outside.ticks + 1, outFrom, tick, at).outside = true;
            else if (outside.ticks > 0 && !out.empty() && out.back().outside && tick - out.back().toTick <= join) note(tick, at, tick, at);
            if (int const i = d.rule.missed(g, before); i >= 0 && std::find(seen.begin(), seen.end(), i) == seen.end()) {
                seen.push_back(i);
                ++note(tick, at, tick, at).portals;
            }
        }
        return out;
    }

    std::vector<SecretWay> searchSecretWays(Game const& start, std::vector<uint8_t> const& route, SearchOptions const& opt,
                                            std::atomic<bool> const* cancel, std::function<void(int, int)> const& progress, bool* whole) {
        if (whole) *whole = true;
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

        // every detour is played from the start here: alive, back and within the click limits
        struct Proven {
            int key;
            SecretWay way;
        };
        auto check = [&](int key, std::vector<uint8_t> inputs, std::vector<Proven>& found) {
            size_t const same = static_cast<size_t>(std::mismatch(route.begin(), route.end(), inputs.begin(), inputs.end()).first - route.begin());
            SecretWay w;
            if (!measure(way, inputs, same, w)) return false;
            if (ticksWithinRules(inputs, rules, search_impl::heldButtons(start), true, {}, start.tick) != inputs.size()) return false;
            w.inputs = std::move(inputs);
            found.push_back({key, std::move(w)});
            return true;
        };

        SearchOptions proof = opt;
        proof.threads = 1;
        proof.threadChoices.clear();
        proof.antiSecretWay = proof.portalDebt = proof.flyExitTries = proof.archive = false;
        proof.preferFewInputs = proof.centerClicks = proof.humanClicks = false;
        proof.onRoute = nullptr;
        proof.onPrefix = nullptr;
        proof.threadInit = nullptr;
        // The real search goes on from there, further each time, until the detour is back or ends the level. `been`: where the
        // tries of this place were and still not back; another one that comes by there would only do the same again.
        auto prove = [&](Exit const& e, std::vector<Proven>& found, std::vector<Way::Spot>& been) {
            SearchOptions o = proof;
            o.priorInputs = e.inputs;
            int const whole = static_cast<int>(way.spots.size());
            for (int horizon = static_cast<int>(4.0 * tps); !stopped(); horizon *= 2) {
                bool const last = horizon >= 2 * whole;
                o.horizonTicks = last ? 0 : horizon;
                o.maxTicks = 150L * horizon;
                o.timeLimit = opt.timeLimit > 0 ? std::max(0.01, left()) : 0.0;
                SearchResult const r = searchPath(e.game, o, cancel);
                if (!r.success) return false;
                std::vector<uint8_t> inputs = e.inputs;
                inputs.insert(inputs.end(), r.inputs.begin(), r.inputs.end());
                if (check(e.key, std::move(inputs), found)) return true;
                if (last || static_cast<int>(r.inputs.size()) < horizon) return false;
                Game g = e.game;
                for (uint8_t const b : r.inputs) stepTick(g, b);
                Way::Spot const at{g.p1.x, g.p1.y, g.isDualMode ? g.p2.y : 0.f, formOf(g), true};
                if (std::any_of(been.begin(), been.end(), [&](Way::Spot const& s) {
                        return s.form == at.form && std::fabs(s.x - at.x) <= kColumn && std::fabs(s.y - at.y) <= kColumn && std::fabs(s.y2 - at.y2) <= kColumn;
                    }))
                    return false;
                been.push_back(at);
            }
            return false;
        };

        // job(i) for each i < n, on all threads: the results do not depend on how many there are
        int const threads = std::max(1, opt.threads > 0 ? opt.threads : static_cast<int>(std::thread::hardware_concurrency()));
        auto const caller = std::this_thread::get_id();
        auto spread = [&](size_t n, auto&& job) {
            std::atomic<size_t> next{0};
            auto work = [&] {
                for (size_t i; (i = next.fetch_add(1)) < n && !stopped();) job(i);
            };
            std::vector<Thread> others;
            for (size_t k = 1; k < std::min(static_cast<size_t>(threads), n); ++k)
                others.emplace_back([&] {
                    if (opt.threadInit) opt.threadInit();
                    work();
                });
            work();
            for (Thread& t : others) t.join();
        };

        std::unordered_set<int> proven;
        size_t const parts = way.stretches.size();
        std::atomic<size_t> finished{0};
        auto report = [&](size_t stage, size_t of) {
            if (progress && std::this_thread::get_id() == caller)
                progress(static_cast<int>((stage * 100 + finished.load() * 100 / std::max<size_t>(1, of)) / (2 * kPasses.size())), kSecretWays);
        };
        auto keep = [&](std::vector<std::vector<Proven>>& found) {
            for (auto& part : found)
                for (Proven& p : part)
                    if (proven.insert(p.key).second) out.push_back(std::move(p.way));
        };
        for (size_t pass = 0; pass < kPasses.size() && !stopped(); ++pass) {
            finished = 0;
            std::vector<std::vector<Exit>> exits(parts);
            std::vector<std::vector<Proven>> swept(parts);
            spread(parts, [&](size_t i) {
                size_t const first = i * way.stretch;
                PressMeters const meters = metersAfter({route.begin(), route.begin() + static_cast<long>(first)}, rules, start.tick + static_cast<int>(first), search_impl::heldButtons(start));
                auto known = [&](int key) {
                    return proven.contains(key) || std::any_of(swept[i].begin(), swept[i].end(), [&](Proven const& p) { return p.key == key; });
                };
                Sweep sweep(way, route, rules, start.tick, kPasses[pass], KeyHash::splitmix(pass));
                exits[i] = sweep.run(i, meters, known, [&](int key, std::vector<uint8_t> inputs) { check(key, std::move(inputs), swept[i]); },
                                     [&](size_t) { report(2 * pass, parts); return !stopped(); });
                ++finished;
            });
            keep(swept);

            // where a detour got out, but not back while it was swept
            std::map<int, std::vector<Exit>> places;
            for (auto& part : exits)
                for (Exit& e : part)
                    if (auto& at = places[e.key]; !proven.contains(e.key) && at.size() < kTries) at.push_back(std::move(e));
            std::vector<std::vector<Exit>> tries;
            for (auto& [key, list] : places) tries.push_back(std::move(list));
            std::vector<std::vector<Proven>> searched(tries.size());
            finished = 0;
            spread(tries.size(), [&](size_t i) {
                report(2 * pass + 1, tries.size());
                std::vector<Way::Spot> been;
                for (Exit const& e : tries[i])
                    if (stopped() || prove(e, searched[i], been)) break;
                ++finished;
            });
            keep(searched);
        }

        if (whole) *whole = !stopped();

        // one stay outside can be entered at several places, it ends at the same one
        int const same = static_cast<int>(tps);
        std::stable_sort(out.begin(), out.end(), lasting);
        std::vector<SecretWay> ways;
        for (SecretWay& w : out)
            if (w.portals > 0 || !w.outside || std::none_of(ways.begin(), ways.end(), [&](SecretWay const& o) { return o.outside && o.toTick >= w.fromTick && std::abs(o.toTick - w.toTick) < same; }))
                ways.push_back(std::move(w));
        return ways;
    }

    std::vector<SecretGhost> secretGhosts(Game const& start, std::vector<uint8_t> const& route, std::vector<SecretWay> const& ways) {
        std::vector<SecretGhost> out;
        if (!start.world) return out;
        constexpr double kLeadSeconds = 3.0;     // seen that long before its way starts, no longer: it would be a crowd
        constexpr double kEscapedSeconds = 1.0;  // outside for that long and never back: clearly gone
        StructureMap structure;
        structure.build(*start.world);
        structure.buildIntent(*start.world);
        auto const beyond = [&](Game const& g) { return structure.beyondEverything(g.p1) || (g.isDualMode && structure.beyondEverything(g.p2)); };
        auto const poseOf = [](Player const& p, bool there) {
            using Ghost = SecretGhost;
            Ghost::Mode const mode = p.isShip ? Ghost::Ship : p.isBall ? Ghost::Ball : p.isBird ? Ghost::Ufo : p.isDart ? Ghost::Wave : p.isRobot ? Ghost::Robot
                                     : p.isSpider ? Ghost::Spider : p.isSwing ? Ghost::Swing : Ghost::Cube;
            return Ghost::Pose{p.x, p.y, p.rotation, mode, p.vehicleSize < 1.f, p.isUpsideDown, p.isGoingLeft, there};
        };

        // in the order they start: all of them go along with the route up to some tick, so that part is played only once
        int const lead = static_cast<int>(kLeadSeconds * start.world->tps);
        std::vector<std::array<size_t, 3>> parts;  // tick of the first pose, ticks shared with the route, way
        for (size_t i = 0; i < ways.size(); ++i) {
            if (ways[i].inputs.empty()) continue;
            size_t const same = static_cast<size_t>(std::mismatch(route.begin(), route.end(), ways[i].inputs.begin(), ways[i].inputs.end()).first - route.begin());
            parts.push_back({static_cast<size_t>(std::max(0, ways[i].fromTick - lead)), same, i});
        }
        auto const sharedTicks = [](std::array<size_t, 3> const& part) { return std::min(part[0], part[1]); };
        std::sort(parts.begin(), parts.end(), [&](auto const& a, auto const& b) { return std::pair{sharedTicks(a), a} < std::pair{sharedTicks(b), b}; });
        Game along = start;
        size_t played = 0;
        for (auto const& part : parts) {
            SecretWay const& way = ways[part[2]];
            for (; played < sharedTicks(part) && !along.died && !along.completed; ++played) stepTick(along, route[played]);
            Game g = along;
            SecretGhost ghost;
            ghost.fromTick = static_cast<int>(part[0]);
            ghost.from = way.from;
            int outside = 0;
            for (size_t t = played; t < way.inputs.size(); ++t) {
                stepTick(g, way.inputs[t]);
                if (g.died || g.completed) break;
                if (t < part[0]) continue;
                ghost.poses.push_back({poseOf(g.p1, true), poseOf(g.p2, g.isDualMode)});
                if (static_cast<int>(t) < way.fromTick) continue;
                if (way.to < 100.0) {
                    if (static_cast<int>(t) >= way.toTick) break;
                } else if (way.outside) {
                    outside = beyond(g) ? outside + 1 : 0;
                    ghost.escapes = outside >= static_cast<int>(kEscapedSeconds * start.world->tps);
                    if (ghost.escapes) break;
                }
            }
            if (!ghost.poses.empty()) out.push_back(std::move(ghost));
        }
        std::stable_sort(out.begin(), out.end(), [](SecretGhost const& a, SecretGhost const& b) { return a.fromTick < b.fromTick; });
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
