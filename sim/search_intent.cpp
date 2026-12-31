// The intended way, read from the level: gates between two free standing obstacles, and the portals of two player
// sections, each of which belongs to one of the players.

#include "search_internal.hpp"

#include <unordered_set>

namespace ap::sim {
    namespace search_impl {
        namespace {
            constexpr float kNone = 1e30f;
            constexpr float kAround = 45.f;   // widest way around a gate that counts as squeezing past it
            constexpr float kWider = 1.75f;   // a way around this much wider than the gate may be the way itself
            constexpr float kSlack = 4.f;     // a gate the player only just fits through is left alone
            constexpr float kOpen = 22.f;     // free space on both sides of a wall of spikes
            constexpr float kPullAhead = 450.f;
            constexpr float kPullStep = 10.f;
            constexpr float kLane = 200.f;    // furthest portal that belongs to a lane next to a player

            struct Box {
                float x0, y0, x1, y1;
                bool round = false;  // saw
            };

            Box boxOf(Obj const& o) { return {o.rect.x, o.rect.y, o.rect.x + o.rect.w, o.rect.y + o.rect.h, o.radius > 0.f}; }

            bool touch(Box const& a, Box const& b, float gap) {
                return a.x0 <= b.x1 + gap && b.x0 <= a.x1 + gap && a.y0 <= b.y1 + gap && b.y0 <= a.y1 + gap;
            }

            int rootOf(std::vector<int>& up, int i) {
                while (up[static_cast<size_t>(i)] != i) i = up[static_cast<size_t>(i)] = up[static_cast<size_t>(up[static_cast<size_t>(i)])];
                return i;
            }
        }

        // rows, columns and staggered walls of spikes: a line between each two neighbours
        template <class Near>
        void buildFencesOf(std::vector<Box> const& hazards, Near const& wallsNear, std::vector<IntentMap::Fence>& fences) {
            struct Link {
                int a, b;
            };
            std::vector<Link> links;
            std::vector<int> up(hazards.size());
            std::vector<int> count(hazards.size(), 1);
            for (size_t i = 0; i < up.size(); ++i) up[i] = static_cast<int>(i);
            // a spike about where the wall would go on: in a tunnel, the next one across is a wall or nothing
            auto isThere = [&](float x, float y, float dy) {
                auto it = std::lower_bound(hazards.begin(), hazards.end(), x - 52.f, [](Box const& b, float at) { return b.x0 < at; });
                for (; it != hazards.end() && it->x0 <= x + 12.f; ++it)
                    if (!it->round && it->x1 - it->x0 <= 40.f && it->y1 - it->y0 <= 40.f && std::fabs((it->x0 + it->x1) * 0.5f - x) < 12.f &&
                        std::fabs((it->y0 + it->y1) * 0.5f - y) < dy)
                        return true;
                return false;
            };
            auto goesOn = [&](Box const& a, Box const& b) {
                float const ax = (a.x0 + a.x1) * 0.5f, ay = (a.y0 + a.y1) * 0.5f;
                float const bx = (b.x0 + b.x1) * 0.5f, by = (b.y0 + b.y1) * 0.5f;
                float const dy = std::fabs(by - ay) < 14.f ? 20.f : 12.f;  // a row may be uneven
                return isThere(2.f * bx - ax, 2.f * by - ay, dy) || isThere(2.f * ax - bx, 2.f * ay - by, dy);
            };
            // room to come from and to go to, on both sides: next to a wall it is only a pocket
            auto open = [&](IntentMap::Fence const& f) {
                float const mx = (f.x0 + f.x1) * 0.5f, my = (f.y0 + f.y1) * 0.5f;
                bool const flat = std::fabs(f.x1 - f.x0) >= std::fabs(f.y1 - f.y0);
                bool blocked = false;
                auto look = [&](Box const& o) {
                    if (flat ? (o.x0 > mx + 1.f || o.x1 < mx - 1.f) : (o.y0 > my + 1.f || o.y1 < my - 1.f)) return;
                    float const lo = flat ? o.y0 - my : o.x0 - mx;
                    float const hi = flat ? o.y1 - my : o.x1 - mx;
                    if (lo < kOpen && hi > -kOpen) blocked = true;
                };
                wallsNear(mx - kOpen, mx + kOpen, look);
                auto it = std::lower_bound(hazards.begin(), hazards.end(), mx - kOpen - 200.f, [](Box const& b, float x) { return b.x0 < x; });
                for (; it != hazards.end() && it->x0 <= mx + kOpen; ++it) look(*it);
                return !blocked;
            };
            for (size_t i = 0; i < hazards.size(); ++i) {
                Box const& a = hazards[i];
                if (a.round || a.x1 - a.x0 > 40.f || a.y1 - a.y0 > 40.f) continue;  // saws are no wall
                for (size_t j = i + 1; j < hazards.size() && hazards[j].x0 <= a.x0 + 60.f; ++j) {
                    Box const& b = hazards[j];
                    if (b.round || b.x1 - b.x0 > 40.f || b.y1 - b.y0 > 40.f) continue;
                    float const dx = std::fabs((a.x0 + a.x1) - (b.x0 + b.x1)) * 0.5f;
                    float const dy = std::fabs((a.y0 + a.y1) - (b.y0 + b.y1)) * 0.5f;
                    if (dx > 31.f || dy > 31.f || dx + dy < 1.f) continue;
                    bool const same = std::fabs((a.x1 - a.x0) - (b.x1 - b.x0)) < 1.f && std::fabs((a.y1 - a.y0) - (b.y1 - b.y0)) < 1.f;
                    if ((dy > 14.f && !same) || !goesOn(a, b)) continue;
                    links.push_back({static_cast<int>(i), static_cast<int>(j)});
                    int const ra = rootOf(up, static_cast<int>(i));
                    int const rb = rootOf(up, static_cast<int>(j));
                    if (ra == rb) continue;
                    up[static_cast<size_t>(rb)] = ra;
                    count[static_cast<size_t>(ra)] += count[static_cast<size_t>(rb)];
                }
            }
            for (Link const& l : links) {
                if (count[static_cast<size_t>(rootOf(up, l.a))] < 4) continue;
                Box const& a = hazards[static_cast<size_t>(l.a)];
                Box const& b = hazards[static_cast<size_t>(l.b)];
                IntentMap::Fence f{(a.x0 + a.x1) * 0.5f, (a.y0 + a.y1) * 0.5f, (b.x0 + b.x1) * 0.5f, (b.y0 + b.y1) * 0.5f};
                if (f.x0 > f.x1) f = {f.x1, f.y1, f.x0, f.y0};
                if (open(f)) fences.push_back(f);
            }
            std::sort(fences.begin(), fences.end(), [](IntentMap::Fence const& a, IntentMap::Fence const& b) { return a.x0 < b.x0; });
        }

        void IntentMap::build(World const& w) {
            gates.clear();
            fences.clear();
            lanePortals.clear();

            // walls sorted by x, and hazards that never move
            std::vector<Box> walls;
            std::vector<Box> hazards;
            float widest = 0;
            for (auto const& o : w.objs) {
                if (o.disabled || o.rect.w > 3000.f || o.rect.h > 3000.f) continue;
                if (o.type == Solid || o.type == Slope) {
                    walls.push_back(boxOf(o));
                    widest = std::max(widest, o.rect.w);
                } else if (o.type == Hazard && !o.movable && o.rect.w > 0.f && o.rect.h > 0.f) {
                    hazards.push_back(boxOf(o));
                }
            }
            auto byX = [](Box const& a, Box const& b) { return a.x0 != b.x0 ? a.x0 < b.x0 : a.y0 < b.y0; };
            std::sort(walls.begin(), walls.end(), byX);
            std::sort(hazards.begin(), hazards.end(), byX);
            auto wallsNear = [&](float x0, float x1, auto const& f) {
                auto it = std::lower_bound(walls.begin(), walls.end(), x0 - widest, [](Box const& a, float x) { return a.x0 < x; });
                for (; it != walls.end() && it->x0 <= x1; ++it)
                    if (it->x1 >= x0) f(*it);
            };

            // hazards that touch are one obstacle, and so is a wall of the same spikes one grid cell apart
            auto stacked = [](Box const& a, Box const& b) {
                return !a.round && !b.round && std::fabs((a.x1 - a.x0) - (b.x1 - b.x0)) < 1.f && std::fabs((a.y1 - a.y0) - (b.y1 - b.y0)) < 1.f &&
                       std::fabs(a.x0 - b.x0) < 31.f && std::fabs(a.y0 - b.y0) < 31.f;
            };
            std::vector<int> up(hazards.size());
            for (size_t i = 0; i < up.size(); ++i) up[i] = static_cast<int>(i);
            for (size_t i = 0; i < hazards.size(); ++i)
                for (size_t j = i + 1; j < hazards.size() && hazards[j].x0 <= std::max(hazards[i].x1 + 3.f, hazards[i].x0 + 31.f); ++j)
                    if (touch(hazards[i], hazards[j], 3.f) || stacked(hazards[i], hazards[j])) up[static_cast<size_t>(rootOf(up, static_cast<int>(j)))] = rootOf(up, static_cast<int>(i));
            buildFencesOf(hazards, wallsNear, fences);
            std::unordered_map<int, Box> merged;
            for (size_t i = 0; i < hazards.size(); ++i) {
                auto const [it, fresh] = merged.try_emplace(rootOf(up, static_cast<int>(i)), hazards[i]);
                if (fresh) continue;
                Box& b = it->second;
                b = {std::min(b.x0, hazards[i].x0), std::min(b.y0, hazards[i].y0), std::max(b.x1, hazards[i].x1), std::max(b.y1, hazards[i].y1), b.round};
            }

            // free standing: not on a wall, not one of a long row of the same thing (the edge of the play area)
            std::vector<Box> all;
            for (auto const& e : merged) all.push_back(e.second);
            std::sort(all.begin(), all.end(), byX);
            std::unordered_set<uint64_t> places;
            auto place = [](float x, float y) {
                return (static_cast<uint64_t>(static_cast<uint32_t>(std::lround(x))) << 32) | static_cast<uint32_t>(std::lround(y));
            };
            for (Box const& b : all) places.insert(place((b.x0 + b.x1) * 0.5f, (b.y0 + b.y1) * 0.5f));
            auto inRow = [&](Box const& b) {
                float const x = (b.x0 + b.x1) * 0.5f;
                float const y = (b.y0 + b.y1) * 0.5f;
                int n = 1;
                for (int side : {-1, 1})
                    for (int k = 1; k <= 4; ++k) {
                        bool any = false;
                        for (int dx = -1; dx <= 1 && !any; ++dx)
                            for (int dy = -1; dy <= 1 && !any; ++dy)
                                any = places.count(place(x + static_cast<float>(side * k * 30 + dx), y + static_cast<float>(dy))) != 0;
                        if (!any) break;
                        ++n;
                    }
                return n >= 4;
            };
            std::vector<Box> free;
            for (Box const& b : all) {
                if (b.x1 - b.x0 > 200.f || inRow(b)) continue;
                bool onWall = false;
                wallsNear(b.x0 - 4.f, b.x1 + 4.f, [&](Box const& o) { onWall = onWall || touch(b, o, 4.f); });
                if (!onWall) free.push_back(b);
            }

            for (size_t i = 0; i < free.size(); ++i) {
                Box const& a = free[i];
                for (size_t j = 0; j < free.size(); ++j) {
                    Box const& b = free[j];
                    if (b.x0 > a.x1) break;
                    if (b.y0 <= a.y1) continue;  // `b` is the one above
                    float const x0 = std::max(a.x0, b.x0);
                    float const x1 = std::min(a.x1, b.x1);
                    if (x1 - x0 < 0.5f * std::min(a.x1 - a.x0, b.x1 - b.x0)) continue;
                    Gate gate{(x0 + x1) * 0.5f, a.y1, b.y0, -kNone, kNone};
                    if (gate.hi - gate.lo < 8.f || gate.hi - gate.lo > 100.f) continue;
                    // the ways around: from an obstacle to the next wall or hazard past it (hazards of a row are 30 apart)
                    bool blocked = false;
                    for (Box const& h : all) {
                        if (h.x0 > gate.x + 15.f) break;
                        if (h.x1 >= gate.x && h.x0 <= gate.x && h.y0 < gate.hi - 1.f && h.y1 > gate.lo + 1.f) blocked = true;
                        if (h.x1 < gate.x - 15.f) continue;
                        if (h.y1 <= a.y0) gate.roomLo = std::max(gate.roomLo, h.y1);
                        if (h.y0 >= b.y1) gate.roomHi = std::min(gate.roomHi, h.y0);
                    }
                    if (blocked) continue;
                    wallsNear(gate.x, gate.x, [&](Box const& o) {
                        if (o.y0 < gate.hi && o.y1 > gate.lo) blocked = true;
                        if (o.y1 <= a.y0) gate.roomLo = std::max(gate.roomLo, o.y1);
                        if (o.y0 >= b.y1) gate.roomHi = std::min(gate.roomHi, o.y0);
                    });
                    // a wide way around may well be the way
                    float const around = std::min(kAround, kWider * (gate.hi - gate.lo));
                    if (a.y0 - gate.roomLo > around) gate.roomLo = a.y0;
                    if (gate.roomHi - b.y1 > around) gate.roomHi = b.y1;
                    if (!blocked) gates.push_back(gate);
                }
            }
            std::sort(gates.begin(), gates.end(), [](Gate const& a, Gate const& b) { return a.x < b.x; });

            if (!w.twoPlayer) return;
            for (size_t i = 0; i < w.objs.size(); ++i) {
                Obj const& o = w.objs[i];
                if (o.disabled || o.movable) continue;
                bool const kind = o.isSpeedPortal() || isGameModePortal(o.type) || o.type == NormalGravityPortal ||
                                  o.type == InverseGravityPortal || o.type == RegularSizePortal || o.type == MiniSizePortal;
                if (!kind) continue;
                Box const b = boxOf(o);
                lanePortals.push_back({b.x1, b.y0, b.y1, o.id, {static_cast<int>(i)}});
            }
            // a tall stack or a long row of the same portal is one portal
            std::sort(lanePortals.begin(), lanePortals.end(), [](LanePortal const& a, LanePortal const& b) {
                return a.x != b.x ? a.x < b.x : a.yLo < b.yLo;
            });
            std::vector<LanePortal> out;
            for (LanePortal& p : lanePortals) {
                bool joined = false;
                for (size_t k = out.size(); k-- > 0 && out.size() - k <= 24 && !joined;) {
                    LanePortal& o = out[k];
                    if (o.x < p.x - 65.f || o.id != p.id || p.yLo > o.yHi + 6.f || o.yLo > p.yHi + 6.f) continue;
                    o.yLo = std::min(o.yLo, p.yLo);
                    o.yHi = std::max(o.yHi, p.yHi);
                    o.members.push_back(p.members[0]);
                    o.x = std::max(o.x, p.x);
                    joined = true;
                }
                if (!joined) out.push_back(std::move(p));
            }
            std::sort(out.begin(), out.end(), [](LanePortal const& a, LanePortal const& b) { return a.x < b.x; });
            lanePortals = std::move(out);
        }

        // true if a two player section has a portal for one of the players in the next few blocks
        bool IntentMap::lanesAhead(float x) const {
            auto const it = std::upper_bound(lanePortals.begin(), lanePortals.end(), x, [](float at, LanePortal const& a) { return at < a.x; });
            return it != lanePortals.end() && it->x < x + kPullAhead;
        }

        // true if the way from (x0, y0) to (x1, y1) goes through a wall of spikes
        bool IntentMap::crossesFence(float x0, float y0, float x1, float y1) const {
            auto it = std::lower_bound(fences.begin(), fences.end(), x0 - 32.f, [](Fence const& f, float x) { return f.x0 < x; });
            auto side = [](float ax, float ay, float bx, float by, float x, float y) { return (bx - ax) * (y - ay) - (by - ay) * (x - ax); };
            for (; it != fences.end() && it->x0 <= x1; ++it) {
                if (it->x1 < x0) continue;
                float const a = side(it->x0, it->y0, it->x1, it->y1, x0, y0);
                float const b = side(it->x0, it->y0, it->x1, it->y1, x1, y1);
                float const c = side(x0, y0, x1, y1, it->x0, it->y0);
                float const d = side(x0, y0, x1, y1, it->x1, it->y1);
                if ((a < 0.f) != (b < 0.f) && (c < 0.f) != (d < 0.f)) return true;
            }
            return false;
        }

        // what a state pays for leaving the intended way this tick: a gate flown around, or a portal of a two player
        // section that neither player took
        int IntentMap::cost(Game const& g, float prevX, float prevY, float prevY2, SearchOptions const& opt, Pass (&passes)[2], float* missedLane) const {
            Player const& p = g.p1;
            if (p.isSideways || g.isPlatformer || !(prevX < p.x) || p.x - prevX > 100.f) return 0;
            int cost = 0;
            // through a wall of spikes and on; a tip that dips between two spikes and comes back is no way through
            auto wall = [&](Player const& q, float y, Pass& pass) {
                if (std::fabs(q.y - y) > 30.f) {  // teleport
                    pass = {};
                } else if (crossesFence(prevX, y, q.x, q.y)) {
                    pass = pass.x > q.x - 90.f ? Pass{} : Pass{q.x, q.y};
                } else if (pass.x > -1e29f && (std::fabs(q.y - pass.y) > 20.f || q.x - pass.x > 45.f)) {
                    pass = {};
                    cost += opt.missedPortalCost * 2;
                }
            };
            if (!fences.empty()) {
                wall(g.p1, prevY, passes[0]);
                if (g.isDualMode) wall(g.p2, prevY2, passes[1]);
            }
            auto flies = [](Player const& q) { return q.isShip || q.isBird || q.isDart || q.isSwing; };
            auto it = std::upper_bound(gates.begin(), gates.end(), prevX, [](float x, Gate const& a) { return x < a.x; });
            auto const last = std::upper_bound(it, gates.end(), p.x, [](float x, Gate const& a) { return x < a.x; });
            if (it != last) {
                auto check = [&](Player const& q) {
                    if (!flies(q)) return;
                    float const half = playerRect(q).h * 0.5f;
                    bool missed = false;
                    // another gate next to this one will do as well
                    for (auto k = it; k != last; ++k) missed = missed || (k->hi - k->lo > 2.f * half + kSlack && q.y > k->roomLo && q.y < k->roomHi && !(q.y > k->lo && q.y < k->hi));
                    for (auto k = it; missed && k != gates.begin() && (k - 1)->x > prevX - 20.f; --k)
                        if (q.y > (k - 1)->lo && q.y < (k - 1)->hi) missed = false;
                    for (auto k = it; missed && k != gates.end() && k->x < p.x + 20.f; ++k)
                        if (q.y > k->lo && q.y < k->hi) missed = false;
                    if (missed) cost += opt.missedPortalCost;
                };
                check(g.p1);
                if (g.isDualMode) check(g.p2);
            }
            if (g.twoPlayerMode && g.isDualMode) {
                auto lane = std::upper_bound(lanePortals.begin(), lanePortals.end(), prevX,
                                             [](float x, LanePortal const& a) { return x < a.x; });
                for (; lane != lanePortals.end() && lane->x <= p.x; ++lane) {
                    auto away = [&](Player const& q) { return std::max({0.f, lane->yLo - q.y, q.y - lane->yHi}); };
                    if (std::min(away(g.p1), away(g.p2)) > kLane) continue;
                    bool taken = false;
                    bool active = false;
                    for (int m : lane->members) {
                        taken = taken || portalTakenBy(g, m);
                        active = active || !const_cast<Game&>(g).obj(m).disabled();
                    }
                    if (!active || taken) continue;
                    cost += opt.missedPortalCost * 2;
                    if (missedLane) *missedLane = lane->x;
                }
                // the lanes part long before the portal: a pull towards the next one that nobody is going for
                if (std::floor(p.x / kPullStep) != std::floor(prevX / kPullStep)) {
                    int pull = 0;
                    for (; lane != lanePortals.end() && lane->x <= p.x + kPullAhead; ++lane) {
                        float const away = std::min(std::max({0.f, lane->yLo - g.p1.y, g.p1.y - lane->yHi}),
                                                    std::max({0.f, lane->yLo - g.p2.y, g.p2.y - lane->yHi}));
                        if (away < (flies(g.p1) ? 45.f : 60.f) || away > kLane) continue;
                        if (lane->x - p.x < 0.f || portalTakenBy(g, lane->members[0]) ||
                            const_cast<Game&>(g).obj(lane->members[0]).disabled())
                            continue;
                        // on the ground a lane is chosen by one jump or flip, long before it matters
                        pull = std::max(pull, opt.missedPortalCost / (flies(g.p1) ? 50 : 5));
                    }
                    cost += pull;
                }
            }
            return cost;
        }

    }
}
