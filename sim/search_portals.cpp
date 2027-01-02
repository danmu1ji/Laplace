// Hard rule of the anti-secret-way: a game mode, size, speed or gravity portal on the way of a player has to be taken, unless
// the player already is in the state it sets and did not go around it. Of portals of the same kind at the same
// x one is enough for each player; in a two player part the second one of such a pair belongs to the other player. Portals
// behind a wall belong to another way, which only excuses a player whose own side of the wall is a way as well: not one
// outside of everything, and in a two player part not one without an orb, pad or portal around. Two players on the same
// way leave out the portals of the other one. When both went by and nobody took a portal, no wall excuses them. A size or
// gravity portal alone is often an obstacle, so those only count in two player parts.

#include "search_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace ap::sim {
    namespace search_impl {

        namespace {
            constexpr float kSameGate = 22.f;  // portals this close in x are one choice
            constexpr float kFar = 300.f;      // higher or lower than that it is another part of the level
            constexpr float kPair = 200.f;     // two portals of a pair are at most this far apart
            constexpr float kCol = 30.f;
            constexpr float kRepeat = 600.f;   // the same portal again within that
            constexpr float kOutside = 250.f;  // no wall for that long on the other side: outside
            constexpr float kLaneGap = 40.f;   // spikes closer than that to both belong to the same lane
            constexpr float kBehind = 60.f;    // this close behind a teleport, its lane ends before the portal
            constexpr float kFastest = 800.f;  // units a second, with some slack
            constexpr float kWall = 7.5f;      // the same for the walls: steep lanes must not jump over one between two columns
            constexpr int kAround = 20;        // of those to both sides, there a way shows something of its own
            constexpr float kEntry = 150.f;    // a portal this far back, in line with this one, led to it
            constexpr float kSlice = 3.f;      // steps in x to look for spikes with
            constexpr float kThin = 3.5f;      // a mini wave just fits through less than its size: it dives past single spikes
            constexpr float kBeyond = 25.f;    // a tip between two spikes is not through them yet
            constexpr float kTunnel = 90.f;    // higher than that it is no tunnel
            constexpr float kMini = 18.f;      // height of a mini player
            constexpr float kStack = 20.f;     // spikes one above the other over at least that height
            constexpr float kRoom = 30.f;      // room for a player behind a wall
            constexpr float kTogether = 60.f;  // players closer than that in x pass a portal together

            bool sizeOnly(Obj const& o) { return o.type == MiniSizePortal || o.type == RegularSizePortal; }
            bool isGravity(Obj const& o) { return o.type == NormalGravityPortal || o.type == InverseGravityPortal || o.type == GravityTogglePortal; }
            bool counts(Obj const& o) {
                return isGameModePortal(o.type) || o.type == MiniSizePortal || o.type == RegularSizePortal || o.isSpeedPortal() || isGravity(o);
            }

            // portals of different kinds next to each other are not a choice
            int kindOf(Obj const& o) { return o.isSpeedPortal() ? 1 : isGravity(o) ? 2 : sizeOnly(o) ? 3 : 0; }

            float speedOf(Obj const& o) {
                switch (o.id) {
                case ObjId::SpeedSlow: return 0.7f;
                case ObjId::SpeedFast: return 1.1f;
                case ObjId::SpeedFaster: return 1.3f;
                case ObjId::SpeedFastest: return 1.6f;
                default: return 0.9f;
                }
            }

            bool changesNothing(Player const& p, Obj const& o) {
                if (o.isSpeedPortal()) return std::fabs(p.playerSpeed - speedOf(o)) < 0.01f;
                switch (o.type) {
                case NormalGravityPortal: return !p.isUpsideDown;
                case InverseGravityPortal: return p.isUpsideDown;
                case GravityTogglePortal: return false;
                case RegularSizePortal: return !(p.vehicleSize < 1.f);
                case MiniSizePortal: return p.vehicleSize < 1.f;
                case ShipPortal: return p.isShip;
                case UfoPortal: return p.isBird;
                case BallPortal: return p.isBall;
                case WavePortal: return p.isDart;
                case RobotPortal: return p.isRobot;
                case SpiderPortal: return p.isSpider;
                case SwingPortal: return p.isSwing;
                default: return !(p.isShip || p.isBird || p.isBall || p.isDart || p.isRobot || p.isSpider || p.isSwing);
                }
            }

            bool takenBy(Game const& g, int idx, int who) {
                auto const* const s = g.osFind(idx);
                return s && (who == 1 ? s->activatedByPlayer1 : s->activatedByPlayer2);
            }

            float awayFrom(Rect const& r, float y) { return std::max({0.f, r.y - y, y - (r.y + r.h)}); }
            float gapOf(Rect const& a, Rect const& b) { return std::max({0.f, a.y - (b.y + b.h), b.y - (a.y + a.h)}); }

            // calls f(index, rect) for every portal whose right end is in [lo, hi)
            template <class F>
            void each(PortalRule const& rule, Game const& g, float lo, float hi, F&& f) {
                auto it = std::lower_bound(rule.fixed.begin(), rule.fixed.end(), std::make_pair(lo, -1));
                for (; it != rule.fixed.end() && it->first < hi; ++it)
                    f(it->second, g.world->objs[static_cast<size_t>(it->second)].rect);
                static thread_local std::vector<int> found;
                rule.moving.find(g, lo, hi, found);
                for (int const i : found) {
                    Rect const r = trigRectCached(g, i);
                    if (r.maxX() >= lo && r.maxX() < hi) f(i, r);
                }
            }

            // what was taken of the portals next to this one
            struct Gate {
                std::array<bool, 2> took{};
                float pair = 1e30f;  // height between it and the nearest one that was taken
                int different = 0;   // that many of them were taken
            };
            Gate gateOf(PortalRule const& rule, Game const& g, int portal, Rect const& at) {
                Gate out;
                int const kind = kindOf(g.world->objs[static_cast<size_t>(portal)]);
                each(rule, g, at.maxX() - 3.f * kSameGate, at.maxX() + 3.f * kSameGate, [&](int i, Rect const& r) {
                    if (std::fabs(r.midX() - at.midX()) > kSameGate || kindOf(g.world->objs[static_cast<size_t>(i)]) != kind) return;
                    out.different += takenBy(g, i, 1) || takenBy(g, i, 2);
                    for (int who : {1, 2})
                        if (takenBy(g, i, who)) {
                            out.took[static_cast<size_t>(who - 1)] = true;
                            out.pair = std::min(out.pair, gapOf(r, at));
                        }
                });
                return out;
            }

            bool meets(Rect const& box, Rect const& r) {
                return box.x < r.maxX() && box.maxX() > r.x;
            }

            // it went on ahead of the player instead of being left behind
            bool overtook(Obj const& o, Rect const& r, Player const& p) { return o.movable && r.midX() > p.x; }

            // distance in height of a portal a player has just parted from; one that moves may be level with it only now or only
            // before, so that is next to it, and 0 is for flown through without any effect
            float partedBy(Obj const& o, Rect const& r, float y, float yBefore) {
                float const now = awayFrom(r, y);
                return now <= 0.f && o.movable && awayFrom(r, yBefore) > 0.f ? 0.1f : now;
            }

            // f(index, rect, height of the player next to it) for the portals a player has just passed without anyone taking them
            template <class F>
            void eachPassed(PortalRule const& rule, Game const& g, PortalRule::Near const& before, int who, F&& f) {
                Player const& p = who == 1 ? g.p1 : g.p2;
                size_t const w = static_cast<size_t>(who - 1);
                auto open = [&](int i) { return !portalTakenBy(g, i) && !const_cast<Game&>(g).obj(i).disabled(); };
                if (float const from = before.back[w], to = playerRect(p).x; to > from && to < from + rule.reach)
                    for (size_t k = rule.firstFrom(from); k < rule.fixed.size() && rule.fixed[k].first <= to; ++k)
                        if (int const i = rule.fixed[k].second; rule.fixed[k].first > from && open(i))
                            f(i, g.world->objs[static_cast<size_t>(i)].rect, std::fabs(p.y - before.y[w]) < 2.f * rule.reach ? before.y[w] : p.y);
                for (int k = 0; k < before.n; ++k) {
                    auto const [i, x] = before.portals[static_cast<size_t>(k)];
                    if (before.who[static_cast<size_t>(k)] != who || std::fabs(p.x - x) > kCol || !open(i)) continue;
                    if (Rect const r = trigRectCached(g, i); !meets(playerRect(p), r) && std::fabs(r.midX() - p.x) < 3.f * kCol) f(i, r, p.y);
                }
            }

            using Spans = std::vector<std::pair<float, float>>;
            Spans const* columnAt(std::vector<Spans> const& cols, float x, float step = kCol) {
                long const c = static_cast<long>(std::floor(x / step));
                return c < 0 || c >= static_cast<long>(cols.size()) ? nullptr : &cols[static_cast<size_t>(c)];
            }
            bool anyIn(Spans const* col, float lo, float hi) {
                return col && std::any_of(col->begin(), col->end(), [&](auto const& b) { return b.second > lo && b.first < hi; });
            }

            // a wall, or rows of spikes, between two heights at x
            bool parted(PortalRule const& rule, float x, float a, float b) {
                auto const [lo, hi] = std::minmax(a, b);
                if (anyIn(columnAt(rule.walls, x, kWall), lo, hi)) return true;
                if (hi - lo < kLaneGap) return false;
                int n = 0;
                for (int k = -2; k <= 2; ++k) n += anyIn(columnAt(rule.dividers, x + static_cast<float>(k) * kCol), lo, hi);
                return n >= 2;
            }

            // the gap between the walls of a column that shares the most with [lo, hi], or else the nearest one
            std::pair<float, float> gapAt(Spans const* col, float lo, float hi) {
                std::pair<float, float> best{-1e30f, 1e30f};
                if (!col || col->empty()) return best;
                float most = -1e30f;
                float from = -1e30f;
                for (size_t i = 0; i <= col->size(); ++i) {
                    float const to = i < col->size() ? (*col)[i].first : 1e30f;
                    if (float const shared = std::min(hi, to) - std::max(lo, from); shared > most) {
                        most = shared;
                        best = {from, to};
                    }
                    if (i < col->size()) from = (*col)[i].second;
                }
                return best;
            }

            // Whether the level leads along the height y at x: some orb, pad or portal in the same gap between the walls, or
            // walls on both sides nearly all the way, they may be single slopes.
            // `open`: most of the way around has no wall on the side away from `other`. Then only what lies beyond the wall
            // that parts it from there counts, the rest belongs to the ways below or above.
            bool hasWay(PortalRule const& rule, float x, float y, float other, bool& open) {
                bool const above = y > other;
                int free = 0;
                int closed = 0;
                std::array<std::pair<float, float>, 2 * kAround + 1> gaps;
                auto const at = [&](int k) { return x + static_cast<float>(k) * kWall; };
                gaps[kAround] = gapAt(columnAt(rule.walls, x, kWall), y, y);
                for (int const side : {-1, 1})
                    for (int k = 1; k <= kAround; ++k) {
                        auto const& last = gaps[static_cast<size_t>(kAround + side * (k - 1))];
                        gaps[static_cast<size_t>(kAround + side * k)] = gapAt(columnAt(rule.walls, at(side * k), kWall), std::max(last.first, y - kOutside), std::min(last.second, y + kOutside));
                    }
                for (auto const& gap : gaps) {
                    free += above ? gap.second > y + kOutside : gap.first < y - kOutside;
                    closed += gap.first > y - kOutside && gap.second < y + kOutside;
                }
                open = free > kAround;
                if (closed * 4 >= static_cast<int>(gaps.size()) * 3) return true;
                auto const edge = gaps[kAround];
                for (int k = -kAround; k <= kAround; ++k) {
                    Spans const* const own = columnAt(rule.marks, at(k), kWall);
                    if (!own) continue;
                    auto const& gap = gaps[static_cast<size_t>(kAround + k)];
                    for (auto const& [lo, hi] : *own) {
                        float const mid = (lo + hi) * 0.5f;
                        if (mid > gap.first && mid < gap.second && (!open || (above ? mid > edge.first : mid < edge.second))) return true;
                    }
                }
                return false;
            }

            // a wall between two heights, at x or close to it
            bool walled(PortalRule const& rule, float x, float lo, float hi) {
                for (int k = -2; k <= 2; ++k)
                    if (anyIn(columnAt(rule.walls, x + static_cast<float>(k) * kCol, kWall), lo, hi)) return true;
                return false;
            }

            // another way, and the height y is on one of the level as well
            bool excused(PortalRule const& rule, Rect const& r, float y, bool two) {
                float const edge = r.y > y ? r.y : r.maxY();
                if (awayFrom(r, y) <= 0.f || !parted(rule, r.midX(), y, edge)) return false;
                bool open = false;
                if (two) return hasWay(rule, r.midX(), y, edge, open);
                if (!(edge > y ? walled(rule, r.midX(), y - kOutside, y) : walled(rule, r.midX(), y, y + kOutside))) return false;
                return hasWay(rule, r.midX(), y, edge, open) || !open;
            }

            // bottom and top of what an obstacle fills at x
            std::pair<float, float> solidIn(Obj const& o, float x) {
                Rect const& r = o.rect;
                if (o.type != Slope || r.w <= 0.f) return {r.y, r.maxY()};
                float const part = std::clamp((x - r.x) / r.w, 0.f, 1.f);
                float const surface = r.y + r.h * (o.slopeUphill ? part : 1.f - part);
                bool const facesDown = o.slopeDir == 1 || o.slopeDir == 3 || o.slopeDir == 5 || o.slopeDir == 6;
                return facesDown ? std::pair{surface, r.maxY()} : std::pair{r.y, surface};
            }

            // more inside a wall than out of it
            bool sunk(PortalRule const& rule, Rect const& r) { return anyIn(columnAt(rule.walls, r.midX(), kWall), r.midY(), r.midY()); }

            // neither in a wall nor beyond the last one, where it waits for those who left the level
            bool onSomeWay(PortalRule const& rule, Rect const& r, float y) {
                if (sunk(rule, r)) return false;
                bool const above = r.midY() > y;
                for (int k = -2; k <= 2; ++k)
                    if (anyIn(columnAt(rule.built, r.midX() + static_cast<float>(k) * kCol), above ? r.maxY() : r.y - kOutside, above ? r.maxY() + kOutside : r.y)) return true;
                return false;
            }

            // The player took a portal in line with this one just before, nothing stands between the two, and now there is a
            // wall: gone around it. That is no other way, and it counts for portals that change nothing as well. Not when the
            // other player is in there: then the level has sent this one elsewhere.
            bool wentAround(PortalRule const& rule, Game const& g, Rect const& r, float y, float otherY, int who) {
                if (awayFrom(r, y) <= 0.f || !parted(rule, r.midX(), y, r.y > y ? r.y : r.maxY())) return false;
                if (parted(rule, r.midX(), y, otherY) && !parted(rule, r.midX(), otherY, r.midY())) return false;
                bool found = false;
                each(rule, g, r.maxX() - kEntry, r.maxX() - kSameGate, [&](int i, Rect const& from) {
                    if (found || !takenBy(g, i, who) || std::fabs(from.midY() - r.midY()) > kCol) return;
                    auto const [lo, hi] = std::minmax(from.midY(), r.midY());
                    for (float x = from.midX(); x < r.midX(); x += kWall)
                        if (anyIn(columnAt(rule.walls, x, kWall), lo - 1.f, hi + 1.f)) return;
                    found = true;
                });
                return found;
            }

            bool sameMode(Player const& a, Player const& b) {
                return a.isShip == b.isShip && a.isBird == b.isBird && a.isDart == b.isDart && a.isBall == b.isBall && a.isRobot == b.isRobot && a.isSpider == b.isSpider && a.isSwing == b.isSwing;
            }

            // Nobody went through the tunnel that leads to a portal, and this player is the one next to it.
            bool aroundTunnel(PortalRule::Lane const& l, float mid, float y, float otherY) {
                auto const outside = [&](float at) { return at < l.lo || at > l.hi; };
                float const away = std::fabs(y - mid);
                return outside(y) && outside(otherY) && away < kTunnel && away < std::fabs(otherY - mid);
            }

            // The wave portal of a player led into a gap between walls that it did not fly into, nor did the other player, who is
            // in the same corridor as it: one of the two lanes is left empty. -1, or that portal.
            int emptyLane(PortalRule const& rule, Game const& g, float from, int who, float otherY) {
                Player const& p = who == 1 ? g.p1 : g.p2;
                if (rule.lanes.empty()) return -1;
                float const to = playerRect(p).x;
                if (to <= from || to > from + rule.reach) return -1;
                float const half = p.x - to;  // lanes are left where the middle of the player is
                auto it = std::lower_bound(rule.lanes.begin(), rule.lanes.end(), from + half, [](PortalRule::Lane const& l, float x) { return l.x <= x; });
                for (; it != rule.lanes.end() && it->x <= p.x; ++it) {
                    Player const& other = who == 1 ? g.p2 : g.p1;
                    if (it->kind == PortalRule::Lane::Split || it->kind == PortalRule::Lane::Modes) {
                        if (it->kind == PortalRule::Lane::Modes && sameMode(p, other)) continue;
                        bool const same = (p.y > it->hi && otherY > it->hi) || (p.y < it->lo && otherY < it->lo);
                        if (same && std::fabs(p.x - other.x) < kTogether && !anyIn(columnAt(rule.walls, it->x, kWall), std::min(p.y, otherY), std::max(p.y, otherY)) &&
                            std::min(awayFrom({0.f, it->lo, 0.f, it->hi - it->lo}, p.y), awayFrom({0.f, it->lo, 0.f, it->hi - it->lo}, otherY)) < kTunnel) return it->portal;
                        continue;
                    }
                    if (it->kind == PortalRule::Lane::Tunnel) {
                        if (aroundTunnel(*it, g.world->objs[static_cast<size_t>(it->portal)].rect.midY(), p.y, otherY) && !portalTakenBy(g, it->portal)) return it->portal;
                        continue;
                    }
                    if (!p.isDart) continue;
                    auto const outside = [&](float y) { return y < it->lo || y > it->hi; };
                    if (std::fabs(p.x - other.x) < kTogether && outside(p.y) && outside(otherY) && (p.y > it->hi) == (otherY > it->hi) && !anyIn(columnAt(rule.walls, it->x, kWall), std::min(p.y, otherY), std::max(p.y, otherY)) && takenBy(g, it->portal, who)) return it->portal;
                }
                return -1;
            }
            bool crossesLane(PortalRule const& rule, float from, float to) {
                auto const it = std::lower_bound(rule.lanes.begin(), rule.lanes.end(), from, [](PortalRule::Lane const& l, float x) { return l.x <= x; });
                return it != rule.lanes.end() && it->x <= to;
            }

            bool applies(PortalRule const& rule, Game const& g, PortalRule::Near const& before) {
                if (g.isPlatformer || g.completed) return false;
                if (before.n > 0) return true;
                auto const crosses = [&](Player const& p, float from) {
                    float const to = playerRect(p).x;
                    size_t const k = rule.firstFrom(from);
                    return to > from && ((k < rule.fixed.size() && rule.fixed[k].first <= to) || crossesLane(rule, from + p.x - to, p.x));
                };
                return crosses(g.p1, before.back[0]) || (g.isDualMode && crosses(g.p2, before.back[1]));
            }
            bool sideways(Player const& p) { return p.isSideways || p.isGoingLeft; }
        }

        void PortalRule::build(World const& w) {
            std::vector<Rect> teleports;
            for (Obj const& o : w.objs)
                if (o.type == TeleportPortal && !o.disabled && !o.movable) teleports.push_back(o.rect);
            // whoever flies in the lane of the portal is somewhere else before reaching it
            auto behindTeleport = [&](Rect const& r) {
                return std::any_of(teleports.begin(), teleports.end(), [&](Rect const& t) {
                    return t.x < r.x && t.x > r.x - kBehind && t.y <= r.y && t.maxY() >= r.maxY();
                });
            };
            fixed.clear();
            std::vector<int> movable;
            walls.clear();
            dividers.clear();
            built.clear();
            marks.clear();
            reach = static_cast<float>(kFastest / w.tps) * 2.f;
            for (size_t i = 0; i < w.objs.size(); ++i) {
                Obj const& o = w.objs[i];
                if ((o.type == Solid || o.type == Slope || o.type == Hazard) && !o.disabled && o.rect.maxX() > 0.f && o.rect.w < 3000.f && o.rect.h < 3000.f) {
                    // a wall counts where it crosses the middle of a column, a spike wherever it is
                    auto add = [&](std::vector<Spans>& cols, float step, bool middle) {
                        size_t const last = static_cast<size_t>(o.rect.maxX() / step);
                        if (cols.size() <= last) cols.resize(last + 1);
                        for (size_t c = static_cast<size_t>(std::max(0.f, o.rect.x) / step); c <= last; ++c) {
                            float const mid = (static_cast<float>(c) + 0.5f) * step;
                            if (!middle || (o.rect.x < mid + 1.f && o.rect.maxX() > mid - 1.f)) cols[c].push_back(solidIn(o, mid));
                        }
                    };
                    if (o.type != Hazard) add(built, kCol, false);
                    if (o.type != Hazard && !o.movable) add(walls, kWall, true);
                    if (!o.movable) add(dividers, kCol, false);
                }
                if (!o.disabled && !o.movable && o.rect.x > 0.f && (o.isRing() || o.isPad() || o.isPortal() || o.isSpeedPortal())) {
                    size_t const c = static_cast<size_t>(o.rect.midX() / kWall);
                    if (marks.size() <= c) marks.resize(c + 1);
                    marks[c].emplace_back(o.rect.y, o.rect.maxY());
                }
                if (!counts(o) || o.disabled || (!o.movable && behindTeleport(o.rect))) continue;
                if (o.movable)
                    movable.push_back(static_cast<int>(i));
                else
                    fixed.emplace_back(o.rect.maxX(), static_cast<int>(i));
            }
            moving.build(w, movable);
            std::sort(fixed.begin(), fixed.end());
            // nobody fits between two walls this close: the gap is one as well
            std::vector<std::pair<size_t, std::pair<float, float>>> gaps;
            for (size_t c = 0; c < walls.size(); ++c)
                for (size_t n = c + 2; n < std::min(walls.size(), c + 4); ++n)
                    for (auto const& a : walls[c])
                        for (auto const& b : walls[n])
                            if (gapOf({0.f, a.first, 0.f, a.second - a.first}, {0.f, b.first, 0.f, b.second - b.first}) < 2.f * kWall)
                                for (size_t k = c + 1; k < n; ++k)
                                    if (!anyIn(&walls[k], std::min(a.first, b.first), std::max(a.second, b.second))) gaps.push_back({k, {(a.first + b.first) * 0.5f, (a.second + b.second) * 0.5f}});
            for (auto const& [c, span] : gaps) walls[c].push_back(span);
            for (auto* cols : {&walls, &dividers, &built})
                for (auto& col : *cols) {
                    std::sort(col.begin(), col.end());
                    size_t n = 0;
                    for (auto const& b : col)
                        if (n > 0 && b.first <= col[n - 1].second + 1.f) col[n - 1].second = std::max(col[n - 1].second, b.second);
                        else col[n++] = b;
                    col.resize(n);
                }
            firstIn.assign(fixed.empty() ? 1 : static_cast<size_t>(std::max(0.f, fixed.back().first) / kCol) + 2, 0);
            for (size_t c = 0; c < firstIn.size(); ++c)
                firstIn[c] = static_cast<uint32_t>(std::lower_bound(fixed.begin(), fixed.end(), std::make_pair(static_cast<float>(c) * kCol, -1)) - fixed.begin());
            repeated.clear();
            auto typeOf = [&](size_t k) { return w.objs[static_cast<size_t>(fixed[k].second)].type; };
            for (size_t k = 0; k < fixed.size(); ++k)
                for (size_t n = k + 1; n < fixed.size() && fixed[n].first < fixed[k].first + kRepeat; ++n) {
                    if (fixed[n].first < fixed[k].first + kSameGate || !isGameModePortal(typeOf(n))) continue;
                    if (typeOf(n) == typeOf(k)) repeated.push_back(fixed[k].second);
                    break;
                }
            std::sort(repeated.begin(), repeated.end());
            findLanes(w);
        }

        void PortalRule::findSplits(World const& w) {
            if (fixed.empty()) return;
            auto const marked = [&](float from, float to, float lo, float hi) {
                for (float x = from; x <= to; x += kWall)
                    if (Spans const* const col = columnAt(marks, x, kWall); col && std::any_of(col->begin(), col->end(), [&](auto const& m) { return (m.first + m.second) * 0.5f > lo && (m.first + m.second) * 0.5f < hi; })) return true;
                return false;
            };
            std::vector<Rect> spikes;
            for (Obj const& o : w.objs)
                if (o.type == Hazard && !o.disabled && !o.movable && o.radius <= 0.f && o.rect.w < kCol && o.rect.h < kCol) spikes.push_back(o.rect);
            std::sort(spikes.begin(), spikes.end(), [](Rect const& a, Rect const& b) { return a.midX() < b.midX(); });
            for (size_t c = 1; c + 1 < walls.size(); ++c)
                for (size_t k = 0; k < walls[c].size(); ++k) {
                    auto const [lo, hi] = walls[c][k];
                    if (hi - lo > kTunnel || anyIn(&walls[c + 1], lo, hi)) continue;  // not where a platform ends
                    size_t from = c;
                    while (from > 0 && c - from < 80 && std::any_of(walls[from - 1].begin(), walls[from - 1].end(), [&](auto const& b) { return b.second > lo && b.first < hi && b.second - b.first <= kTunnel; })) --from;
                    float const end = static_cast<float>(c + 1) * kWall;
                    if (static_cast<float>(c - from + 1) * kWall < 1.5f * kCol) continue;
                    auto it = std::lower_bound(spikes.begin(), spikes.end(), end, [](Rect const& s, float x) { return s.midX() < x; });
                    for (; it != spikes.end() && it->midX() < end + 1.5f * kCol; ++it) {
                        float const x = it->midX();
                        float bottom = 1e30f, top = -1e30f;
                        int n = 0;
                        for (auto s = it; s != spikes.end() && s->midX() < x + 2.f; ++s)
                            if (s->maxY() > lo - kCol && s->y < hi + kCol) {
                                bottom = std::min(bottom, s->y);
                                top = std::max(top, s->maxY());
                                ++n;
                            }
                        if (n < 3 || top < lo || bottom > hi) continue;
                        // the next walls below and above, and the room up to them
                        auto const gap = gapAt(columnAt(built, x), bottom, top);
                        if (gap.first > bottom || gap.second < top || bottom - gap.first < kRoom || gap.second - top < kRoom || gap.second - gap.first > kFar) continue;
                        float const back = static_cast<float>(from) * kWall;
                        if (!marked(back, x + kCol, top, gap.second) || !marked(back, x + kCol, gap.first, bottom)) continue;
                        size_t const next = std::min(firstFrom(x), fixed.size() - 1);
                        lanes.push_back({x, bottom, top, fixed[next].second, Lane::Split});
                        break;
                    }
                }
            // A saw in the middle of a corridor, or the middle of a platform, with something to take right above and right below,
            // `aside` or more away from it.
            auto const between = [&](float x, float reach, float lo, float hi, float aside) {
                float floor = lo - kTunnel;
                float roof = hi + kTunnel;
                if (Spans const* const col = columnAt(built, x))
                    for (auto const& b : *col) {
                        if (b.second <= lo) floor = std::max(floor, b.second);
                        if (b.first >= hi) roof = std::min(roof, b.first);
                    }
                if (lo - floor < kRoom || roof - hi < kRoom) return;
                if (!marked(x - reach, x + reach, hi + aside, roof) || !marked(x - reach, x + reach, floor, lo - aside)) return;
                lanes.push_back({x, lo, hi, fixed[std::min(firstFrom(x), fixed.size() - 1)].second, Lane::Modes});
            };
            for (Obj const& o : w.objs)
                if (o.type == Hazard && !o.disabled && !o.movable && o.radius > 0.f && o.radius < kCol) between(o.rect.midX(), 1.5f * kCol + kWall, o.rect.midY() - o.radius, o.rect.midY() + o.radius, kCol - o.radius);
            for (size_t c = 1; c < walls.size(); ++c)
                for (auto const& [lo, hi] : walls[c]) {
                    if (hi - lo > kTunnel || anyIn(&walls[c - 1], lo, hi)) continue;  // where a platform begins
                    size_t to = c;
                    while (to + 1 < walls.size() && to - c < 80 && std::find(walls[to + 1].begin(), walls[to + 1].end(), std::pair{lo, hi}) != walls[to + 1].end()) ++to;
                    float const wide = static_cast<float>(to - c + 1) * kWall;
                    if (wide >= 1.5f * kCol) between(static_cast<float>(c) * kWall + wide * 0.5f, wide * 0.5f, lo, hi, 0.f);
                }
        }

        void PortalRule::findLanes(World const& w) {
            lanes.clear();
            if (!w.twoPlayer) return;
            std::vector<Rect> hazards;
            for (Obj const& o : w.objs)
                if (o.type == Hazard && !o.disabled && !o.movable) hazards.push_back(o.rect);
            // spikes leave some height open all the way from x0 to x1
            auto passable = [&](float x0, float x1, float lo, float hi, float need = kThin) {
                std::vector<Rect> spikes;
                for (Rect const& h : hazards)
                    if (h.x < x1 && h.maxX() > x0 && h.y < hi && h.maxY() > lo) spikes.push_back(h);
                std::sort(spikes.begin(), spikes.end(), [](Rect const& a, Rect const& b) { return a.y < b.y; });
                for (float x = x0; x <= x1; x += kSlice) {
                    float top = lo;
                    bool free = false;
                    for (Rect const& s : spikes) {
                        if (s.x > x || s.maxX() < x) continue;
                        free = free || s.y - top >= need;
                        top = std::max(top, s.maxY());
                    }
                    if (!free && hi - top < need) return false;
                }
                return true;
            };
            auto const spikeIn = [&](float x0, float x1, float lo, float hi) {
                float first = 1e30f;
                for (Rect const& h : hazards)
                    if (h.midX() >= x0 && h.midX() < x1 && h.midY() > lo && h.midY() < hi) first = std::min(first, h.midX());
                return first;
            };
            // For a lane of a wave: at each stack of spikes in it, whoever passes beyond the outermost one, on the side `above`,
            // went around it.
            auto const addStacks = [&](float x0, float x1, std::pair<float, float> const& lane, bool above, int portal, float mid) {
                std::vector<Rect> in;
                for (Rect const& h : hazards)
                    if (h.midX() > x0 && h.midX() < x1 && h.w < kCol && h.midY() > lane.first && h.midY() < lane.second) in.push_back(h);
                std::sort(in.begin(), in.end(), [](Rect const& a, Rect const& b) { return a.midX() < b.midX(); });
                for (size_t k = 0, next = 0; k < in.size(); k = next) {
                    float lo = 1e30f, hi = -1e30f;
                    for (next = k; next < in.size() && in[next].midX() < in[k].midX() + 2.f; ++next) {
                        lo = std::min(lo, in[next].y);
                        hi = std::max(hi, in[next].maxY());
                    }
                    // spikes on the other side of `mid` bound the lane's other side
                    if (hi - lo > kStack && (above ? hi > mid : lo < mid)) lanes.push_back({in[k].midX(), above ? lane.first : lo, above ? hi : lane.second, portal});
                }
            };
            auto const byX = [](Lane const& a, Lane const& b) { return a.x < b.x; };
            for (auto const& [end, i] : fixed) {
                if (!isGameModePortal(w.objs[static_cast<size_t>(i)].type)) continue;
                Rect const& r = w.objs[static_cast<size_t>(i)].rect;
                auto const gapOn = [&](float x) { return gapAt(columnAt(walls, x, kWall), r.midY(), r.midY()); };
                auto const closed = [&](std::pair<float, float> const& gap) { return gap.first < r.midY() && gap.second > r.midY() && gap.second - gap.first <= kTunnel; };
                float to = r.x;
                while (to > r.x - kLaneGap && !closed(gapOn(to))) to -= kWall;
                if (!closed(gapOn(to))) continue;
                auto const lane = gapOn(to);
                float from = to;
                while (closed(gapOn(from - kWall)) && from > to - kRepeat) from -= kWall;
                if (to - from < kTogether || spikeIn(from, to, lane.first, lane.second) > to || !passable(from, to, lane.first, lane.second, kMini)) continue;
                lanes.push_back({to, lane.first, lane.second, i, Lane::Tunnel});
            }
            findSplits(w);
            std::sort(lanes.begin(), lanes.end(), byX);
            auto const isWave = [&](auto const& f) { return w.objs[static_cast<size_t>(f.second)].type == WavePortal; };
            if (std::none_of(fixed.begin(), fixed.end(), isWave)) return;
            IntentMap spikes;
            spikes.build(w);
            // the heights the wall of spikes next to y covers at x, on the side `above` of y
            auto const fenceAt = [&](float x, float y, bool above) {
                std::vector<std::pair<float, float>> at;
                auto it = std::lower_bound(spikes.fences.begin(), spikes.fences.end(), x - 32.f, [](IntentMap::Fence const& f, float from) { return f.x0 < from; });
                for (; it != spikes.fences.end() && it->x0 <= x; ++it)
                    if (it->x1 >= x) {
                        float const h = it->y0 + (it->y1 - it->y0) * (x - it->x0) / std::max(it->x1 - it->x0, 1.f);
                        if (std::fabs(h - y) < kOutside && (h > y) == above) at.emplace_back(std::fabs(h - y), h);
                    }
                std::sort(at.begin(), at.end());
                std::pair<float, float> out{1e30f, -1e30f};
                float last = at.empty() ? 0.f : at.front().first;
                for (auto const& [away, h] : at) {
                    if (away - last > kLaneGap) break;
                    last = away;
                    out = {std::min(out.first, h), std::max(out.second, h)};
                }
                return out;
            };
            for (auto const& [end, i] : fixed) {
                if (!isWave(std::pair{end, i})) continue;
                Rect const& r = w.objs[static_cast<size_t>(i)].rect;
                float const mid = r.midY();
                auto const gapOn = [&](float x) { return gapAt(columnAt(walls, x, kWall), mid, mid); };
                auto const within = [&](std::pair<float, float> const& gap) { return gap.first < mid && gap.second > mid; };
                // its outer side may be of blocks that can move, where they are at the start
                auto const laneOn = [&](float x) {
                    auto const gap = gapOn(x);
                    auto const all = gapAt(columnAt(built, x), mid, mid);
                    return std::pair{std::max(gap.first, all.first), std::min(gap.second, all.second)};
                };
                auto const closed = [&](std::pair<float, float> const& gap) { return within(gap) && gap.second - gap.first <= kOutside; };
                // a lane between a wall and a wall of spikes: whoever is well beyond the spikes has left it
                for (bool const above : {false, true}) {
                    std::vector<Lane> run;
                    float lo = 1e30f, hi = -1e30f;
                    auto const finish = [&] {
                        if (run.size() > static_cast<size_t>(kTogether / kWall) && passable(run.front().x, run.back().x, lo, hi)) {
                            lanes.insert(lanes.end(), run.begin(), run.end());
                            addStacks(run.front().x - kWall, run.back().x, above ? std::pair{lo, hi + 1.f} : std::pair{lo - 1.f, hi}, above, i, mid);
                        }
                        run.clear();
                        lo = 1e30f;
                        hi = -1e30f;
                    };
                    for (float x = r.maxX(); x < r.midX() + kEntry; x += kWall) {
                        auto const lane = laneOn(x);
                        auto const fence = fenceAt(x, mid, above);
                        float const edge = above ? fence.second + kBeyond : fence.first - kBeyond;
                        bool const bounded = fence.first <= fence.second && within(lane) && (above ? mid - lane.first : lane.second - mid) < kOutside &&
                                             (above ? lane.second - edge : edge - lane.first) > kRoom;
                        if (!bounded) {
                            finish();
                            continue;
                        }
                        run.push_back(above ? Lane{x, lane.first, edge, i} : Lane{x, edge, lane.second, i});
                        lo = std::min(lo, above ? lane.first : fence.first);
                        hi = std::max(hi, above ? fence.second : lane.second);
                    }
                    finish();
                }
                auto last = gapOn(r.midX());
                for (float x = r.midX() + kWall; within(last) && x < r.midX() + kEntry; x += kWall) {
                    auto const gap = gapOn(x);
                    if (!within(gap)) break;
                    Spans const* const col = columnAt(walls, x, kWall);
                    // the rest of the corridor goes on behind the wall
                    bool split = false;
                    bool roof = false;  // the wall is above the lane
                    for (size_t k = 0; col && k < col->size(); ++k) {
                        auto const& [lo, hi] = (*col)[k];
                        float const next = k + 1 < col->size() ? (*col)[k + 1].first : 1e30f;
                        float const before = k > 0 ? (*col)[k - 1].second : -1e30f;
                        roof = roof || (lo == gap.second && std::min(next, last.second) - hi > kRoom);
                        split = split || roof || (hi == gap.first && lo - std::max(before, last.first) > kRoom);
                    }
                    last = gap;
                    auto const lane = laneOn(x);
                    if (!split || !closed(lane)) continue;
                    float to = x;
                    while (closed(laneOn(to)) && to < x + kRepeat) to += kWall;
                    if (within(laneOn(to)) && passable(x, to, lane.first, lane.second)) {
                        lanes.push_back({x, lane.first, lane.second, i});
                        // spikes that stand in it before its wall begins are the start of it
                        float begin = x;
                        for (float at = x; (at = spikeIn(std::max(r.maxX(), at - kCol - 1.f), at, lane.first, lane.second)) < 1e29f;) begin = at;
                        addStacks(begin - 1.f, x, lane, roof, i, roof ? lane.first : lane.second);
                    }
                }
            }
            std::sort(lanes.begin(), lanes.end(), byX);
        }

        // index in `fixed` of the first portal that ends after x
        size_t PortalRule::firstFrom(float x) const {
            size_t const c = x > 0.f ? static_cast<size_t>(x / kCol) : 0;
            if (c >= firstIn.size()) return fixed.size();
            size_t k = firstIn[c];
            while (k < fixed.size() && fixed[k].first <= x) ++k;
            return k;
        }

        void PortalRule::look(Game const& g, Near& out) const {
            out.n = 0;
            int const players = g.isDualMode ? 2 : 1;
            std::array<Rect, 2> const box{playerRect(g.p1), playerRect(players == 2 ? g.p2 : g.p1)};
            out.back = {box[0].x, box[1].x};
            out.y = {g.p1.y, g.p2.y};
            if (moving.lots.empty()) return;
            static thread_local std::vector<int> found;
            moving.find(g, std::min(box[0].x, box[1].x), std::max(box[0].maxX(), box[1].maxX()), found);
            for (int const i : found) {
                Rect const r = trigRectCached(g, i);
                for (int who = 1; who <= players; ++who) {
                    Player const& p = who == 1 ? g.p1 : g.p2;
                    if (out.n == static_cast<int>(out.portals.size()) || !meets(box[static_cast<size_t>(who - 1)], r)) continue;
                    out.who[static_cast<size_t>(out.n)] = static_cast<uint8_t>(who);
                    out.portals[static_cast<size_t>(out.n++)] = {i, p.x};
                }
            }
        }

        int PortalRule::missed(Game const& g, Near const& before, bool solo) const {
            if (!applies(*this, g, before)) return -1;
            bool const two = g.isDualMode && g.twoPlayerMode;
            if (!two && !solo) return -1;
            int found = -1;
            auto check = [&](int who) {
                Player const& p = who == 1 ? g.p1 : g.p2;
                Player const& other = who == 1 ? g.p2 : g.p1;
                if (sideways(p)) return;
                if (two) found = emptyLane(*this, g, before.back[static_cast<size_t>(who - 1)], who, other.y);
                eachPassed(*this, g, before, who, [&](int i, Rect const& r, float y) {
                    if (found >= 0) return;
                    Obj const& o = g.world->objs[static_cast<size_t>(i)];
                    float const mine = partedBy(o, r, y, before.y[static_cast<size_t>(who - 1)]);
                    float const theirs = g.isDualMode ? awayFrom(r, other.y) : 1e30f;
                    if (std::min(mine, theirs) > kFar) return;
                    if (!two && (sizeOnly(o) || isGravity(o) || sunk(*this, r) || std::binary_search(repeated.begin(), repeated.end(), i))) return;
                    if (two && wentAround(*this, g, r, y, other.y, who)) {
                        found = i;
                        return;
                    }
                    bool const passedToo = g.isDualMode && (overtook(o, r, p) ? r.x >= playerRect(other).maxX() : playerRect(other).x >= r.maxX());
                    // flown through without any effect: it does nothing
                    // not next to it, and the other one is still to come: that one decides
                    bool const later = two && !passedToo && mine > kLaneGap && std::fabs(p.x - other.x) > kTogether;
                    bool const away = mine > 0.f && excused(*this, r, y, two);
                    bool const awayToo = passedToo && theirs > 0.f && excused(*this, r, other.y, two);
                    // one player with two icons: the way of one lies between the portal and the other
                    bool const behind = !two && passedToo && mine > 0.f && theirs > 0.f && (y > r.midY()) == (other.y > r.midY());
                    bool const mayTake = mine > 0.f && !later && !changesNothing(p, o) && !away && !(behind && awayToo && theirs < mine);
                    bool const mayTakeToo = passedToo && !o.movable && theirs > 0.f && !changesNothing(other, o) && !awayToo && !(behind && away && mine < theirs);
                    // a portal for each player, one on each way, and both are on the same one
                    bool const together = two && passedToo && mine > 0.f && theirs > 0.f && std::fabs(p.x - other.x) < kTogether &&
                                          !changesNothing(p, o) && !changesNothing(other, o) && !parted(*this, r.midX(), y, other.y) &&
                                          parted(*this, r.midX(), y, r.midY()) && parted(*this, r.midX(), other.y, r.midY());
                    bool const unclaimed = two && passedToo && !o.movable && (mine <= 0.f || theirs <= 0.f || (r.midY() > y) != (r.midY() > other.y) || onSomeWay(*this, r, y));
                    if (!mayTake && !mayTakeToo && !together && !unclaimed) return;
                    Gate const gate = gateOf(*this, g, i, r);
                    if (together && (gate.took[0] || gate.took[1])) {
                        found = i;
                        return;
                    }
                    bool const tookP = gate.took[static_cast<size_t>(who - 1)];
                    bool const tookO = gate.took[static_cast<size_t>(2 - who)];
                    if (!two) {
                        if (!tookP && !tookO) found = i;
                        return;
                    }
                    // both went by: the other way of one player is the way of the other one, so no wall excuses both
                    if (unclaimed && ((!tookP && !tookO) || (gate.different == 1 && gate.pair < kPair))) {
                        bool const his = !changesNothing(p, o);
                        bool const others = !changesNothing(other, o);
                        // nobody took it and it would change only one of them: his if he was closer, or in the same corridor
                        bool const shared = !parted(*this, r.midX(), y, other.y);
                        bool const miss = tookP != tookO ? (tookP ? others : his) : (his && others) || (his && (shared || mine < theirs)) || (others && (shared || theirs < mine));
                        if (miss) {
                            found = i;
                            return;
                        }
                    }
                    bool miss = mayTake && !tookP && (mine <= theirs || (passedToo && parted(*this, r.midX(), other.y, r.midY())) || (tookO && gate.pair < kPair));
                    // the other one went by earlier, when nothing said yet whose portal it is
                    miss = miss || (mayTakeToo && !tookO && (tookP ? gate.pair < kPair : theirs < mine));
                    if (miss) found = i;
                });
            };
            check(1);
            if (g.isDualMode && found < 0) check(2);
            return found;
        }

        int PortalRule::missedBy(Game const& g, Near const& before, int who, float otherY) const {
            if (!applies(*this, g, before)) return -1;
            Player const& p = who == 1 ? g.p1 : g.p2;
            if (sideways(p)) return -1;
            int found = emptyLane(*this, g, before.back[static_cast<size_t>(who - 1)], who, otherY);
            eachPassed(*this, g, before, who, [&](int i, Rect const& r, float y) {
                if (found >= 0) return;
                if (wentAround(*this, g, r, y, otherY, who)) {
                    found = i;
                    return;
                }
                if (changesNothing(p, g.world->objs[static_cast<size_t>(i)]) || excused(*this, r, y, true)) return;
                float const mine = partedBy(g.world->objs[static_cast<size_t>(i)], r, y, before.y[static_cast<size_t>(who - 1)]);
                if (mine <= 0.f || mine > kFar || mine > awayFrom(r, otherY)) return;
                if (!gateOf(*this, g, i, r).took[static_cast<size_t>(who - 1)]) found = i;
            });
            return found;
        }

        size_t ticksWithPortals(Game const& start, std::vector<uint8_t> const& inputs, bool solo) {
            if (!start.world) return inputs.size();
            PortalRule rule;
            rule.build(*start.world);
            if (rule.empty()) return inputs.size();
            Game g = start;
            PortalRule::Near before;
            for (size_t t = 0; t < inputs.size() && !g.died && !g.completed; ++t) {
                rule.look(g, before);
                stepTick(g, inputs[t]);
                if (!g.died && rule.missed(g, before, solo) >= 0) return t;
            }
            return inputs.size();
        }

    }
}
