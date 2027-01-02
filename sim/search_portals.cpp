// Hard rule of the anti-secret-way: a game mode, size, speed or gravity portal on the way of a player has to be taken, unless
// the player already is in the state it sets. Of portals of the same kind at the same
// x one is enough for each player; in a two player part the second one of such a pair belongs to the other player. Portals
// behind a wall belong to another way, which only excuses a player whose own side of the wall is a way as well: not one
// outside of everything, and in a two player part not one without an orb, pad or portal around. Two players on the same
// way leave out the portals of the other one. A size or gravity portal alone is often an obstacle, so those only count in
// two player parts.

#include "search_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <tuple>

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
            constexpr float kTogether = 60.f;  // players closer than that in x pass a portal together

            bool isGravity(Obj const& o) { return o.type == NormalGravityPortal || o.type == InverseGravityPortal; }
            bool counts(Obj const& o) {
                return isGameModePortal(o.type) || o.type == MiniSizePortal || o.type == RegularSizePortal || o.isSpeedPortal() || isGravity(o);
            }

            // portals of different kinds next to each other are not a choice
            int kindOf(Obj const& o) { return o.isSpeedPortal() ? 1 : isGravity(o) ? 2 : 0; }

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

            // calls f(index, rect) for the moving portals that reach into [lo, hi], by index; a few others may be among them
            template <class F>
            void eachMoving(PortalRule const& rule, Game const& g, float lo, float hi, F&& f) {
                constexpr float kSlack = 2.f;  // rounding
                static thread_local std::vector<int> found;
                found.assign(rule.singles.begin(), rule.singles.end());
                for (auto const& b : rule.bundles) {
                    auto const first = rule.bundled.begin() + static_cast<std::ptrdiff_t>(b.begin);
                    auto const last = rule.bundled.begin() + static_cast<std::ptrdiff_t>(b.end);
                    float const moved = trigRectCached(g, first->second).x - first->first;
                    auto it = std::lower_bound(first, last, std::make_pair(lo - moved - b.width - kSlack, -1));
                    for (; it != last && it->first <= hi - moved + kSlack; ++it) found.push_back(it->second);
                }
                if (!rule.bundles.empty()) std::sort(found.begin(), found.end());
                for (int const i : found) f(i, trigRectCached(g, i));
            }

            // calls f(index, rect) for every portal whose right end is in [lo, hi)
            template <class F>
            void each(PortalRule const& rule, Game const& g, float lo, float hi, F&& f) {
                auto it = std::lower_bound(rule.fixed.begin(), rule.fixed.end(), std::make_pair(lo, -1));
                for (; it != rule.fixed.end() && it->first < hi; ++it)
                    f(it->second, g.world->objs[static_cast<size_t>(it->second)].rect);
                eachMoving(rule, g, lo, hi, [&](int i, Rect const& r) {
                    if (r.maxX() >= lo && r.maxX() < hi) f(i, r);
                });
            }

            // what was taken of the portals next to this one
            struct Gate {
                std::array<bool, 2> took{};
                float pair = 1e30f;  // height between it and the nearest one that was taken
            };
            Gate gateOf(PortalRule const& rule, Game const& g, int portal, Rect const& at) {
                Gate out;
                int const kind = kindOf(g.world->objs[static_cast<size_t>(portal)]);
                each(rule, g, at.maxX() - 3.f * kSameGate, at.maxX() + 3.f * kSameGate, [&](int i, Rect const& r) {
                    if (std::fabs(r.midX() - at.midX()) > kSameGate || kindOf(g.world->objs[static_cast<size_t>(i)]) != kind) return;
                    for (int who : {1, 2})
                        if (takenBy(g, i, who)) {
                            out.took[static_cast<size_t>(who - 1)] = true;
                            out.pair = std::min(out.pair, gapOf(r, at));
                        }
                });
                return out;
            }

            bool meets(Rect const& box, Rect const& r) { return box.x < r.maxX() && box.maxX() > r.x; }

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

            // another way, and the height y is on one of the level as well
            bool excused(PortalRule const& rule, Rect const& r, float y, bool two) {
                float const edge = r.y > y ? r.y : r.maxY();
                if (awayFrom(r, y) <= 0.f || !parted(rule, r.midX(), y, edge)) return false;
                bool open = false;
                if (two) return hasWay(rule, r.midX(), y, edge, open);
                bool walled = false;
                for (int k = -2; k <= 2 && !walled; ++k) {
                    Spans const* const col = columnAt(rule.walls, r.midX() + static_cast<float>(k) * kCol, kWall);
                    walled = edge > y ? anyIn(col, y - kOutside, y) : anyIn(col, y, y + kOutside);
                }
                if (!walled) return false;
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

            bool sizeOnly(Obj const& o) { return o.type == MiniSizePortal || o.type == RegularSizePortal; }

            bool applies(PortalRule const& rule, Game const& g, PortalRule::Near const& before) {
                if (g.isPlatformer || g.completed) return false;
                if (before.n > 0) return true;
                auto const crosses = [&](Player const& p, float from) {
                    float const to = playerRect(p).x;
                    size_t const k = rule.firstFrom(from);
                    return to > from && k < rule.fixed.size() && rule.fixed[k].first <= to;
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
            moving.clear();
            walls.clear();
            dividers.clear();
            marks.clear();
            reach = static_cast<float>(kFastest / w.tps) * 2.f;
            for (size_t i = 0; i < w.objs.size(); ++i) {
                Obj const& o = w.objs[i];
                if ((o.type == Solid || o.type == Slope || o.type == Hazard) && !o.disabled && !o.movable && o.rect.maxX() > 0.f && o.rect.w < 3000.f && o.rect.h < 3000.f) {
                    // a wall counts where it crosses the middle of a column, a spike wherever it is
                    auto add = [&](std::vector<Spans>& cols, float step, bool middle) {
                        size_t const last = static_cast<size_t>(o.rect.maxX() / step);
                        if (cols.size() <= last) cols.resize(last + 1);
                        for (size_t c = static_cast<size_t>(std::max(0.f, o.rect.x) / step); c <= last; ++c) {
                            float const mid = (static_cast<float>(c) + 0.5f) * step;
                            if (!middle || (o.rect.x < mid + 1.f && o.rect.maxX() > mid - 1.f)) cols[c].push_back(solidIn(o, mid));
                        }
                    };
                    if (o.type != Hazard) add(walls, kWall, true);
                    add(dividers, kCol, false);
                }
                if (!o.disabled && !o.movable && o.rect.x > 0.f && (o.isRing() || o.isPad() || o.isPortal() || o.isSpeedPortal())) {
                    size_t const c = static_cast<size_t>(o.rect.midX() / kWall);
                    if (marks.size() <= c) marks.resize(c + 1);
                    marks[c].emplace_back(o.rect.y, o.rect.maxY());
                }
                if (!counts(o) || o.disabled || (!o.movable && behindTeleport(o.rect))) continue;
                if (o.movable)
                    moving.push_back(static_cast<int>(i));
                else
                    fixed.emplace_back(o.rect.maxX(), static_cast<int>(i));
            }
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
            for (auto* cols : {&walls, &dividers})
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
            bundles.clear();
            bundled.clear();
            singles.clear();
            std::vector<int> together;
            for (int const i : moving) {
                size_t const k = static_cast<size_t>(i);
                Obj const& o = w.objs[k];
                bool const own = o.kfOpt || o.groupSig < 0 || k >= w.mayHaveDyn.size() || w.mayHaveDyn[k] || (w.hasAreaEffects && w.areaTarget[k]);
                (own ? singles : together).push_back(i);
            }
            auto const keyOf = [&](int i) {
                Obj const& o = w.objs[static_cast<size_t>(i)];
                return std::make_tuple(o.groupSig, static_cast<bool>(o.lockX), o.rect.x, i);
            };
            std::sort(together.begin(), together.end(), [&](int a, int b) { return keyOf(a) < keyOf(b); });
            for (size_t k = 0; k < together.size(); ++k) {
                auto const key = keyOf(together[k]);
                if (k == 0 || std::get<0>(key) != std::get<0>(keyOf(together[k - 1])) || std::get<1>(key) != std::get<1>(keyOf(together[k - 1])))
                    bundles.push_back({k, k, 0.f});
                bundles.back().end = k + 1;
                bundles.back().width = std::max(bundles.back().width, w.objs[static_cast<size_t>(together[k])].rect.w);
                bundled.emplace_back(std::get<2>(key), together[k]);
            }
            repeated.clear();
            auto typeOf = [&](size_t k) { return w.objs[static_cast<size_t>(fixed[k].second)].type; };
            for (size_t k = 0; k < fixed.size(); ++k)
                for (size_t n = k + 1; n < fixed.size() && fixed[n].first < fixed[k].first + kRepeat; ++n) {
                    if (fixed[n].first < fixed[k].first + kSameGate || !isGameModePortal(typeOf(n))) continue;
                    if (typeOf(n) == typeOf(k)) repeated.push_back(fixed[k].second);
                    break;
                }
            std::sort(repeated.begin(), repeated.end());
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
            std::array<Rect, 2> const box{playerRect(g.p1), playerRect(g.p2)};
            out.back = {box[0].x, box[1].x};
            out.y = {g.p1.y, g.p2.y};
            if (moving.empty()) return;
            bool const two = g.isDualMode;
            eachMoving(*this, g, two ? std::min(box[0].x, box[1].x) : box[0].x, two ? std::max(box[0].maxX(), box[1].maxX()) : box[0].maxX(), [&](int i, Rect const& r) {
                for (int who = 1; who <= (two ? 2 : 1); ++who) {
                    if (out.n == static_cast<int>(out.portals.size()) || !meets(box[static_cast<size_t>(who - 1)], r)) continue;
                    out.who[static_cast<size_t>(out.n)] = static_cast<uint8_t>(who);
                    out.portals[static_cast<size_t>(out.n++)] = {i, (who == 1 ? g.p1 : g.p2).x};
                }
            });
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
                eachPassed(*this, g, before, who, [&](int i, Rect const& r, float y) {
                    if (found >= 0) return;
                    Obj const& o = g.world->objs[static_cast<size_t>(i)];
                    float const mine = awayFrom(r, y);
                    float const theirs = g.isDualMode ? awayFrom(r, other.y) : 1e30f;
                    if (std::min(mine, theirs) > kFar) return;
                    if (!two && (sizeOnly(o) || isGravity(o) || sunk(*this, r) || std::binary_search(repeated.begin(), repeated.end(), i))) return;
                    bool const passedToo = g.isDualMode && playerRect(other).x >= r.maxX();
                    // flown through without any effect: it does nothing
                    // not next to it, and the other one is still to come: that one decides
                    bool const later = two && !passedToo && mine > kLaneGap && std::fabs(p.x - other.x) > kTogether;
                    bool const away = mine > 0.f && excused(*this, r, y, two);
                    bool const awayToo = passedToo && theirs > 0.f && excused(*this, r, other.y, two);
                    // one player with two icons: the way of one lies between the portal and the other
                    bool const behind = !two && passedToo && mine > 0.f && theirs > 0.f && (y > r.midY()) == (other.y > r.midY());
                    bool const mayTake = mine > 0.f && !later && !changesNothing(p, o) && !away && !(behind && awayToo && theirs < mine);
                    bool const mayTakeToo = passedToo && !o.movable && theirs > 0.f && !changesNothing(other, o) && !awayToo && !(behind && away && mine < theirs);
                    // a portal for each player, one on each way, and both went through the same one
                    bool const together = two && passedToo && mine > 0.f && theirs > 0.f && std::fabs(p.x - other.x) < kTogether &&
                                          !changesNothing(p, o) && !changesNothing(other, o) && !parted(*this, r.midX(), y, other.y) &&
                                          parted(*this, r.midX(), y, r.midY()) && parted(*this, r.midX(), other.y, r.midY());
                    if (!mayTake && !mayTakeToo && !together) return;
                    Gate const gate = gateOf(*this, g, i, r);
                    if (together && gate.took[0] && gate.took[1]) {
                        found = i;
                        return;
                    }
                    bool const tookP = gate.took[static_cast<size_t>(who - 1)];
                    bool const tookO = gate.took[static_cast<size_t>(2 - who)];
                    if (!two) {
                        if (!tookP && !tookO) found = i;
                        return;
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
            int found = -1;
            eachPassed(*this, g, before, who, [&](int i, Rect const& r, float y) {
                if (found >= 0 || changesNothing(p, g.world->objs[static_cast<size_t>(i)]) || excused(*this, r, y, true)) return;
                float const mine = awayFrom(r, y);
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
