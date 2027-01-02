// Hard rule of the anti-secret-way: a game mode, size, speed or gravity portal on the way of a player has to be taken, unless
// the player already is in the state it sets. Of portals of the same kind at the same
// x one is enough for each player; in a two player part the second one of such a pair belongs to the other player. Portals
// behind a wall are another way, unless the player flies outside of everything. A size or gravity portal alone is often
// an obstacle, so those only count in two player parts.

#include "search_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace ap::sim {
    namespace search_impl {

        namespace {
            constexpr int kEvery = 8;         // ticks between two checks
            constexpr float kSameGate = 22.f;  // portals this close in x are one choice
            constexpr float kFar = 300.f;      // higher or lower than that it is another part of the level
            constexpr float kPair = 200.f;     // two portals of a pair are at most this far apart
            constexpr float kCol = 30.f;
            constexpr float kRepeat = 600.f;   // the same portal again within that
            constexpr float kOutside = 250.f;  // no wall for that long on the other side: outside
            constexpr float kLaneGap = 40.f;   // spikes closer than that to both belong to the same lane
            constexpr float kBehind = 60.f;    // this close behind a teleport, its lane ends before the portal
            constexpr float kFastest = 800.f;  // units a second, with some slack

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

            // calls f(index, rect) for every portal whose right end is in [lo, hi)
            template <class F>
            void each(PortalRule const& rule, Game const& g, float lo, float hi, F&& f) {
                auto it = std::lower_bound(rule.fixed.begin(), rule.fixed.end(), std::make_pair(lo, -1));
                for (; it != rule.fixed.end() && it->first < hi; ++it)
                    f(it->second, g.world->objs[static_cast<size_t>(it->second)].rect);
                for (int const i : rule.moving) {
                    Rect const r = trigRectCached(g, i);
                    if (r.maxX() >= lo && r.maxX() < hi) f(i, r);
                }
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

            bool meets(Player const& p, Rect const& r) {
                Rect const box = playerRect(p);
                return box.x < r.maxX() && box.maxX() > r.x;
            }

            // f(index, rect) for the portals a player has just passed without anyone taking them
            template <class F>
            void eachPassed(PortalRule const& rule, Game const& g, PortalRule::Near const& before, int who, F&& f) {
                Player const& p = who == 1 ? g.p1 : g.p2;
                auto open = [&](int i) { return !portalTakenBy(g, i) && !const_cast<Game&>(g).obj(i).disabled(); };
                if (g.tick % kEvery == 0 && !rule.fixed.empty()) {
                    float const back = playerRect(p).x;
                    auto it = std::lower_bound(rule.fixed.begin(), rule.fixed.end(), std::make_pair(back - rule.reach, -1));
                    for (; it != rule.fixed.end() && it->first < back; ++it)
                        if (open(it->second)) f(it->second, g.world->objs[static_cast<size_t>(it->second)].rect);
                }
                for (int k = 0; k < before.n; ++k) {
                    auto const [i, x] = before.portals[static_cast<size_t>(k)];
                    if (before.who[static_cast<size_t>(k)] != who || std::fabs(p.x - x) > kCol || !open(i)) continue;
                    if (Rect const r = trigRectCached(g, i); !meets(p, r) && std::fabs(r.midX() - p.x) < 3.f * kCol) f(i, r);
                }
            }

            // another way: a wall or rows of spikes between the player and the portal, with the player still inside the level
            bool walledOff(PortalRule const& rule, Player const& p, Rect const& r) {
                if (awayFrom(r, p.y) <= 0.f) return false;
                bool const above = r.y > p.y;
                using Columns = std::vector<std::vector<std::pair<float, float>>>;
                auto any = [&](Columns const& cols, int k, float lo, float hi) {
                    size_t const c = static_cast<size_t>(std::max(0.f, r.midX() + static_cast<float>(k) * kCol) / kCol);
                    return c < cols.size() && std::any_of(cols[c].begin(), cols[c].end(), [&](auto const& b) { return b.second > lo && b.first < hi; });
                };
                float const lo = above ? p.y : r.y + r.h;
                float const hi = above ? r.y : p.y;
                if (!any(rule.walls, 0, lo, hi)) {
                    if (hi - lo < kLaneGap) return false;
                    int n = 0;
                    for (int k = -2; k <= 2; ++k) n += any(rule.dividers, k, lo, hi);
                    if (n < 2) return false;
                }
                for (int k = -2; k <= 2; ++k)
                    if (above ? any(rule.walls, k, p.y - kOutside, p.y) : any(rule.walls, k, p.y, p.y + kOutside)) return true;
                return false;
            }

            bool sizeOnly(Obj const& o) { return o.type == MiniSizePortal || o.type == RegularSizePortal; }

            bool applies(PortalRule const& rule, Game const& g, PortalRule::Near const& before) {
                return (before.n > 0 || (!rule.fixed.empty() && g.tick % kEvery == 0)) && !g.isPlatformer && !g.completed;
            }
            bool sideways(Player const& p) { return p.isSideways || p.isGoingLeft; }
        }

        void PortalRule::build(World const& w) {
            std::vector<Rect> teleports;
            for (Obj const& o : w.objs)
                if (o.type == TeleportPortal && !o.disabled && !o.movable) teleports.push_back(o.rect);
            std::sort(teleports.begin(), teleports.end(), [](Rect const& a, Rect const& b) { return a.x < b.x; });
            // whoever flies in the lane of the portal is somewhere else before reaching it
            auto behindTeleport = [&](Rect const& r) {
                auto it = std::lower_bound(teleports.begin(), teleports.end(), r.x - kBehind,
                                           [](Rect const& t, float x) { return t.x <= x; });
                for (; it != teleports.end() && it->x < r.x; ++it) {
                    if (it->y <= r.y && it->maxY() >= r.maxY()) return true;
                }
                return false;
            };
            fixed.clear();
            moving.clear();
            walls.clear();
            dividers.clear();
            reach = static_cast<float>(kFastest / w.tps) * static_cast<float>(kEvery + 1);
            std::vector<uint32_t> wallCounts;
            std::vector<uint32_t> divCounts;
            size_t maxWallCol = 0;
            size_t maxDivCol = 0;
            bool anyWall = false;
            bool anyDiv = false;
            for (size_t i = 0; i < w.objs.size(); ++i) {
                Obj const& o = w.objs[i];
                if ((o.type == Solid || o.type == Slope || o.type == Hazard) && !o.disabled && !o.movable &&
                    o.rect.maxX() > 0.f && o.rect.w < 3000.f && o.rect.h < 3000.f) {
                    size_t const first = static_cast<size_t>(std::max(0.f, o.rect.x) / kCol);
                    size_t const last = static_cast<size_t>(o.rect.maxX() / kCol);
                    if (last >= divCounts.size()) divCounts.resize(last + 1, 0);
                    for (size_t c = first; c <= last; ++c) ++divCounts[c];
                    anyDiv = true;
                    if (last > maxDivCol) maxDivCol = last;
                    if (o.type != Hazard) {
                        if (last >= wallCounts.size()) wallCounts.resize(last + 1, 0);
                        for (size_t c = first; c <= last; ++c) ++wallCounts[c];
                        anyWall = true;
                        if (last > maxWallCol) maxWallCol = last;
                    }
                }
                if (!counts(o) || o.disabled || (!o.movable && behindTeleport(o.rect))) continue;
                if (o.movable)
                    moving.push_back(static_cast<int>(i));
                else
                    fixed.emplace_back(o.rect.maxX(), static_cast<int>(i));
            }
            if (anyWall) {
                walls.resize(maxWallCol + 1);
                for (size_t c = 0; c <= maxWallCol; ++c)
                    if (wallCounts[c]) walls[c].reserve(wallCounts[c]);
            }
            if (anyDiv) {
                dividers.resize(maxDivCol + 1);
                for (size_t c = 0; c <= maxDivCol; ++c)
                    if (divCounts[c]) dividers[c].reserve(divCounts[c]);
            }
            if (anyWall || anyDiv) {
                for (Obj const& o : w.objs) {
                    if ((o.type == Solid || o.type == Slope || o.type == Hazard) && !o.disabled && !o.movable &&
                        o.rect.maxX() > 0.f && o.rect.w < 3000.f && o.rect.h < 3000.f) {
                        size_t const first = static_cast<size_t>(std::max(0.f, o.rect.x) / kCol);
                        size_t const last = static_cast<size_t>(o.rect.maxX() / kCol);
                        std::pair<float, float> const span{o.rect.y, o.rect.y + o.rect.h};
                        for (size_t c = first; c <= last; ++c) dividers[c].push_back(span);
                        if (o.type != Hazard) {
                            for (size_t c = first; c <= last; ++c) walls[c].push_back(span);
                        }
                    }
                }
            }
            std::sort(fixed.begin(), fixed.end());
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

        void PortalRule::look(Game const& g, Near& out) const {
            out.n = 0;
            for (int const i : moving) {
                Rect const r = trigRectCached(g, i);
                for (int who = 1; who <= (g.isDualMode ? 2 : 1); ++who) {
                    Player const& p = who == 1 ? g.p1 : g.p2;
                    if (out.n == static_cast<int>(out.portals.size()) || !meets(p, r)) continue;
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
                eachPassed(*this, g, before, who, [&](int i, Rect const& r) {
                    if (found >= 0) return;
                    Obj const& o = g.world->objs[static_cast<size_t>(i)];
                    float const mine = awayFrom(r, p.y);
                    float const theirs = g.isDualMode ? awayFrom(r, other.y) : 1e30f;
                    if (std::min(mine, theirs) > kFar) return;
                    if (!two && (sizeOnly(o) || isGravity(o) || std::binary_search(repeated.begin(), repeated.end(), i))) return;
                    bool const passedToo = g.isDualMode && playerRect(other).x >= r.maxX();
                    // flown through without any effect: it does nothing
                    bool const mayTake = mine > 0.f && !changesNothing(p, o) && !walledOff(*this, p, r);
                    bool const mayTakeToo = passedToo && !o.movable && theirs > 0.f && !changesNothing(other, o) && !walledOff(*this, other, r);
                    if (!mayTake && !mayTakeToo) return;
                    Gate const gate = gateOf(*this, g, i, r);
                    bool const tookP = gate.took[static_cast<size_t>(who - 1)];
                    bool const tookO = gate.took[static_cast<size_t>(2 - who)];
                    if (!two) {
                        if (!tookP && !tookO) found = i;
                        return;
                    }
                    bool miss = mayTake && !tookP && (mine <= theirs || (tookO && gate.pair < kPair));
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
            eachPassed(*this, g, before, who, [&](int i, Rect const& r) {
                if (found >= 0 || changesNothing(p, g.world->objs[static_cast<size_t>(i)]) || walledOff(*this, p, r)) return;
                float const mine = awayFrom(r, p.y);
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
