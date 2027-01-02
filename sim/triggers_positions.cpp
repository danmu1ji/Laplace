// Reads of the current position, rectangle, rotation and scale of an object as the triggers left it, with per-step caches.

#include "triggers_internal.hpp"

#include <array>
#include <map>
#include <tuple>

namespace ap::sim {
    // true if the object has its own entry
    bool trigHasDyn(Game const& g, int idx) { return g.trig.on && g.trig.d && dynOf(g, idx) != nullptr; }

    // area trigger offsets of the object this tick, nullptr if none (or all 0)
    AreaOff const* trigAreaOff(Game const& g, int idx) {
        World const& w = *g.world;
        if (!w.hasAreaEffects || !w.areaTarget[static_cast<size_t>(idx)]) return nullptr;
        AreaOff const* off = areaOffFind(g, idx);
        if (!off || (off->dx == 0.f && off->dy == 0.f && off->rot == 0.f && !off->sclOn)) off = nullptr;
        if (tl_areaRecOn) tl_areaReads.push_back(AreaRead{idx, off != nullptr, off ? *off : AreaOff{}});
        return off;
    }

    thread_local bool tl_posCacheOn = false;

    namespace trigger_impl {
        // groupPos with the group offsets cached per motion version, canon: shared offsets even for player groups
        void groupPosCachedImpl(Game const& g, Obj const& o, double& x, double& y, bool canon) {
            if (!tl_posCacheOn || o.grpLen > 8 || o.groupSig < 0 || (canon && tl_undoOn)) {
                if (canon) {
                    bool const prevCanon = tl_canonRead;
                    tl_canonRead = true;
                    groupPos(g, o, x, y);
                    tl_canonRead = prevCanon;
                } else
                    groupPos(g, o, x, y);
                return;
            }
            struct Slot {
                uint64_t ver;
                int sig;
                int n;
                bool player;
                double ox[8];
                double oy[8];
            };
            static thread_local Slot cache[1024];
            TrigMotion const& motion = g.trig.r().M();
            Slot& slot = cache[(static_cast<uint32_t>(o.groupSig) * 2654435761u ^ static_cast<uint32_t>(motion.ver * 0x9e3779b97f4a7c15ull >> 44)) & 1023u];
            if (slot.sig != o.groupSig || slot.ver != motion.ver) {
                slot.sig = o.groupSig;
                slot.ver = motion.ver;
                slot.n = 0;
                slot.player = false;
                PSet const* const pset = psetOf(g);
                size_t const wordCount = motion.movedGroups.size();
                for (short gr : g.world->groupsOf(o)) {
                    if (pset && bitOf(pset->groupBits, gr)) slot.player = true;
                    size_t const word = static_cast<size_t>(static_cast<unsigned short>(gr)) >> 6;
                    if (gr < 0 || word >= wordCount || !((motion.movedGroups[word] >> (gr & 63)) & 1u)) continue;
                    if (auto* off = motion.groupOff.find(gr)) {
                        slot.ox[slot.n] = off->x;
                        slot.oy[slot.n] = off->y;
                        ++slot.n;
                    }
                }
            }
            if (!canon && slot.player) {
                groupPos(g, o, x, y);
                return;
            }
            x = o.posX;
            y = o.posY;
            for (int i = 0; i < slot.n; ++i) {
                if (!o.lockX) x += slot.ox[i];
                y += slot.oy[i];
            }
        }

        // returns the position of an optimized object
        void kfOptPos(Game const& g, Obj const& o, double& x, double& y) {
            auto const& kfGroups = g.world->kfOptGroups;
            PSet const* const pset = psetOf(g);
            TrigPv const* const pv = pset ? g.trig.pv.get() : nullptr;
            if (pset)
                for (short gr : g.world->groupsOf(o))
                    if (bitOf(pset->groupBits, gr)) {
                        if (!pv || pv->kfSnap.size() != kfGroups.size()) {
                            groupPos(g, o, x, y);
                            return;
                        }
                        pRead();
                        break;
                    }
            auto const& snap = g.trig.r().M().kfSnap;
            x = o.posX;
            y = o.posY;
            for (short gr : g.world->groupsOf(o)) {
                auto const it = std::lower_bound(kfGroups.begin(), kfGroups.end(), gr);
                if (it == kfGroups.end() || *it != gr) {
                    TrigMotion const& motion = g.trig.r().M();
                    size_t const word = static_cast<size_t>(static_cast<unsigned short>(gr)) >> 6;
                    if (gr < 0 || word >= motion.movedGroups.size() || !((motion.movedGroups[word] >> (gr & 63)) & 1u))
                        continue;
                    if (auto* off = offFind(g, gr)) {
                        if (!o.lockX) x += off->x;
                        y += off->y;
                    }
                    continue;
                }
                size_t const i = static_cast<size_t>(it - kfGroups.begin());
                std::pair<double, double> offset{0.0, 0.0};
                if (pset && bitOf(pset->groupBits, gr)) {
                    offset = pv->kfSnap[i];
                    if (offset.first != offset.first) {
                        groupPos(g, o, x, y);
                        return;
                    }
                } else if (i < snap.size())
                    offset = snap[i];
                else
                    continue;
                if (!o.lockX) x += offset.first;
                y += offset.second;
            }
        }

        // position without the area trigger offsets
        void realPosBase(Game const& g, int idx, double& x, double& y) {
            if (tl_canonRead && isPO(g, idx)) {
                pHitAt();
            }
            if (auto* entry = dynOf(g, idx)) {
                x = entry->x;
                y = entry->y;
                return;
            }
            Obj const& o = objAt(g, idx);
            if (o.kfOpt) {
                kfOptPos(g, o, x, y);
                return;
            }
            groupPosCached(g, o, x, y);
        }

    }

    // saves the offsets of the groups of optimized objects
    static void snapOptimizedOffsets(Game& g, int phase) {
        World const& w = *g.world;
        size_t const groupCount = w.kfOptGroups.size();
        if (PSet const* pset = psetOf(g)) {
            bool anyPlayer = false;
            for (short gr : w.kfOptGroups)
                if (bitOf(pset->groupBits, gr)) {
                    anyPlayer = true;
                    break;
                }
            if (anyPlayer) {
                static thread_local std::vector<std::pair<double, double>> curP;
                double const nan = std::numeric_limits<double>::quiet_NaN();
                curP.assign(groupCount, {nan, nan});
                for (size_t i = 0; i < groupCount; ++i) {
                    short const gr = w.kfOptGroups[i];
                    if (!bitOf(pset->groupBits, gr)) continue;
                    curP[i] = {0.0, 0.0};
                    if (auto const* off = offFind(g, gr)) curP[i] = {off->x, off->y};
                }
                TrigPv const* const pv = g.trig.pv.get();
                auto same = [](std::vector<std::pair<double, double>> const& a, std::vector<std::pair<double, double>> const& b) {
                    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0;
                };
                if (!pv || !same(pv->kfSnap, curP)) g.trig.wp().kfSnap = curP;
            }
        }
        TrigMotion const& motion = g.trig.r().M();
        static thread_local std::vector<std::pair<double, double>> cur;
        static thread_local uint64_t sameVer = 0;
        if (motion.ver != 0 && motion.ver == sameVer) return;
        cur.assign(groupCount, {0.0, 0.0});
        bool any = false;
        size_t const wordCount = motion.movedGroups.size();
        for (size_t i = 0; i < groupCount; ++i) {
            short const gr = w.kfOptGroups[i];
            size_t const word = static_cast<size_t>(static_cast<unsigned short>(gr)) >> 6;
            if (word >= wordCount || !((motion.movedGroups[word] >> (gr & 63)) & 1u)) continue;
            if (auto const* off = motion.groupOff.find(gr)) {
                cur[i] = {off->x, off->y};
                any = true;
            }
        }
        if (motion.kfSnap.empty() ? !any : motion.kfSnap == cur) {
            sameVer = motion.ver;
            return;
        }
        struct FM {
            int tick = -1;
            WKey w;
            std::vector<std::pair<RefPtr<TrigHeavy>, RefPtr<TrigHeavy>>> e;
        };
        static thread_local FM fms[2];
        FM& fm = fms[phase];
        if (fm.tick != g.tick || fm.w != g.world) {
            fm.tick = g.tick;
            fm.w = g.world;
            fm.e.clear();
        }
        for (auto const& pair : fm.e)
            if (pair.first == g.trig.h) {
                g.trig.h = pair.second;
                return;
            }
        RefPtr<TrigHeavy> const before = g.trig.h;
        g.trig.wm().Mw().kfSnap = cur;
        if (fm.e.size() < 64) fm.e.emplace_back(before, g.trig.h);
    }

    // saves the optimized objects' offsets at the start of a frame
    void trigFrameSnap(Game& g) {
        World const& w = *g.world;
        if (w.kfOptGroups.empty() || !g.trig.on || !g.trig.h) return;
        if (w.frameStartOf(g.tick) != g.tick) return;
        snapOptimizedOffsets(g, 0);
    }

    // saves the optimized objects' offsets while loading a start position
    void trigLoadSnap(Game& g, int phase) {
        World const& w = *g.world;
        if (w.kfOptGroups.empty() || !g.trig.on || !g.trig.h) return;
        snapOptimizedOffsets(g, phase);
    }

    // saves the optimized objects' offsets after the visible step
    void trigVisibleSnap(Game& g) {
        World const& w = *g.world;
        if (w.kfOptGroups.empty() || !g.trig.on || !g.trig.h) return;
        if (w.frameStartOf(g.tick + 1) != g.tick + 1) return;
        snapOptimizedOffsets(g, 1);
    }

    // debug: prints the position data of an object
    void trigDebugObj(Game const& g, int idx) {
        World const& w = *g.world;
        Obj const& o = objAt(g, idx);
        std::printf("[posdbg] t=%d uid %d id %d movable %d lockX %d centerLike %d", g.tick, o.uid, o.id,
                    o.movable ? 1 : 0, o.lockX ? 1 : 0, w.centerLike[static_cast<size_t>(idx)] ? 1 : 0);
        if (g.trig.on && g.trig.h) {
            if (auto* entry = dynOf(g, idx)) std::printf(" dyn (%.3f, %.3f)", entry->x, entry->y);
            TrigHeavy const& heavy = g.trig.r();
            size_t const wordCount = heavy.M().movedGroups.size();
            for (short gr : w.groupsOf(o)) {
                size_t const word = static_cast<size_t>(static_cast<unsigned short>(gr)) >> 6;
                bool const moved = gr >= 0 && word < wordCount && ((heavy.M().movedGroups[word] >> (gr & 63)) & 1u);
                auto const* off = offFind(g, gr);
                std::printf(" | g%d rel %d moved %d off %s", gr, w.relevantGroup(gr) ? 1 : 0, moved ? 1 : 0,
                            off ? "yes" : "no");
                if (off) std::printf(" (%.3f, %.3f)", off->x, off->y);
            }
        }
        std::printf("\n");
    }

    // shared (canonical) position, where the shared grid stores the object
    void trigSharedPos(Game const& g, int idx, double& x, double& y) {
        if (!g.trig.on || !g.trig.h) {
            Obj const& o = g.world->objs[static_cast<size_t>(idx)];
            x = o.posX;
            y = o.posY;
            return;
        }
        if (isPO(g, idx)) {
            groupPosCanon(g, objAt(g, idx), x, y);
            return;
        }
        realPosBase(g, idx, x, y);
    }

    // real position of an object, area offsets included
    void trigRealPos(Game const& g, int idx, double& x, double& y) {
        realPosBase(g, idx, x, y);
        if (auto* off = trigAreaOff(g, idx)) {
            x += static_cast<double>(off->dx);
            y += static_cast<double>(off->dy);
        }
    }

    thread_local bool tl_rectCacheOn = false;

    // trigRect with the area offset of the object already looked up
    static Rect trigRectWith(Game const& g, int idx, AreaOff const* off);

    // trigRect with a cache keyed by motion and dyn versions
    Rect trigRectCached(Game const& g, int idx) {
        if (!tl_rectCacheOn || !g.trig.d || !g.trig.h) return trigRect(g, idx);
        if (isPO(g, idx)) return trigRect(g, idx);
        if (AreaOff const* off = trigAreaOff(g, idx)) return trigRectWith(g, idx, off);
        struct Slot {
            uint64_t mv;
            uint64_t dv;
            int idx;
            Rect r;
        };
        static thread_local Slot cache[4096];
        static thread_local WKey cacheW;
        if (cacheW != g.world) {
            cacheW = g.world;
            for (auto& entry : cache) entry.idx = -1;
        }
        uint64_t const motionVer = g.trig.r().M().ver;
        uint64_t const dynVer = g.trig.rd().ver;
        Slot& slot = cache[(static_cast<uint32_t>(idx) * 2654435761u ^
                            static_cast<uint32_t>(motionVer * 0x9e3779b97f4a7c15ull >> 40) ^
                            static_cast<uint32_t>(dynVer * 0xc2b2ae3d27d4eb4full >> 44)) & 4095u];
        if (slot.idx == idx && slot.mv == motionVer && slot.dv == dynVer) return slot.r;
        Rect const rect = trigRect(g, idx);
        slot.mv = motionVer;
        slot.dv = dynVer;
        slot.idx = idx;
        slot.r = rect;
        return rect;
    }

    // current collision rect of an object, triggers included (getObjectRect of the game)
    Rect trigRect(Game const& g, int idx) { return trigRectWith(g, idx, trigAreaOff(g, idx)); }

    // rect of an object that triggers moved to (x, y) without turning or scaling it
    static Rect shiftedRect(Obj const& o, double x, double y) {
        if (o.rectGen) return genericObjRectStatic(o, static_cast<float>(x), static_cast<float>(y));
        if (o.useOuterOb && o.obbGen) {
            Point corners[4];
            OBB::cornersFromHalfAxes(corners, Point{static_cast<float>(x) + o.boxOffX, static_cast<float>(y) + o.boxOffY}, o.obbHx, o.obbHy, o.obbVx, o.obbVy);
            return OBB::boundingRectOf(corners);
        }
        Rect rect = o.rect;
        rect.x += static_cast<float>(x) - static_cast<float>(o.posX);
        rect.y += static_cast<float>(y) - static_cast<float>(o.posY);
        return rect;
    }

    static Rect trigRectWith(Game const& g, int idx, AreaOff const* off) {
        Obj const& o = objAt(g, idx);
        double x, y;
        if (off) {
            ObjDyn const* entry = dynOf(g, idx);
            realPosBase(g, idx, x, y);
            x += static_cast<double>(off->dx);
            y += static_cast<double>(off->dy);
            bool const rotated = (entry && entry->rotated) || off->rot != 0.f;
            float const sclX = off->sclOn ? off->sx : (entry && entry->scaled ? entry->sclX : o.scaleX);
            float const sclY = off->sclOn ? off->sy : (entry && entry->scaled ? entry->sclY : o.scaleY);
            bool const scaled = (entry && entry->scaled) || off->sclOn;
            if (rotated || scaled) {
                float const rot = o.rotX + (entry ? entry->rotAcc : 0.f) + off->rot;
                float const rotMod = std::fmod(std::fabs(rot), 90.f);
                if (o.useOuterOb || (entry && entry->outerOb) || rotated) {
                    return objectObbAtStartOffset(const_cast<Game&>(g).obj(idx)).boundingRect();
                }
                float width = sclX * o.width * o.sws;
                float height = sclY * o.height * o.shs;
                if (!rotated) {
                    if (o.rotationAligned) std::swap(width, height);
                } else if (rotMod > 1e-3f)
                    std::swap(width, height);
                return Rect{static_cast<float>(x) + o.boxOffX - width * 0.5f,
                            static_cast<float>(y) + o.boxOffY - height * 0.5f, std::max(width, 0.f),
                            std::max(height, 0.f)};
            }
            if (o.rectGen) return genericObjRectStatic(o, static_cast<float>(x), static_cast<float>(y));
            Rect rect = o.rect;
            rect.x += static_cast<float>(x) - static_cast<float>(o.posX);
            rect.y += static_cast<float>(y) - static_cast<float>(o.posY);
            return rect;
        }
        if (auto* entry = dynOf(g, idx)) {
            if (entry->rotated || entry->scaled || entry->outerOb) {
                float const rot = o.rotX + entry->rotAcc;
                float const rotMod = std::fmod(std::fabs(rot), 90.f);
                if (o.useOuterOb || entry->outerOb || entry->rotated) {
                    return objectObbAtStartOffset(const_cast<Game&>(g).obj(idx)).boundingRect();
                }
                float width = entry->sclX * o.width * o.sws;
                float height = entry->sclY * o.height * o.shs;
                if (!entry->rotated) {
                    if (o.rotationAligned) std::swap(width, height);
                } else if (rotMod > 1e-3f)
                    std::swap(width, height);
                return Rect{static_cast<float>(entry->x) + o.boxOffX - width * 0.5f,
                            static_cast<float>(entry->y) + o.boxOffY - height * 0.5f, std::max(width, 0.f),
                            std::max(height, 0.f)};
            }
            x = entry->x;
            y = entry->y;
        } else
            groupPos(g, o, x, y);
        return shiftedRect(o, x, y);
    }

    void MovedByX::build(World const& w, std::vector<int> const& objs) {
        lots.clear();
        owns.clear();
        static std::atomic<uint64_t> builds{0};
        serial = ++builds;
        std::map<std::tuple<int, bool, bool>, size_t> lotOf;
        for (int const idx : objs) {
            size_t const i = static_cast<size_t>(idx);
            Obj const& o = w.objs[i];
            bool const own = w.mayHaveDyn[i] || (w.hasAreaEffects && w.areaTarget[i]);
            // without a signature nobody is known to share its groups
            int const key = o.groupSig >= 0 ? o.groupSig : -1 - idx;
            auto const [it, fresh] = lotOf.try_emplace({key, o.lockX != 0, own}, lots.size());
            if (fresh) lots.push_back(Lot{idx, 0.f, own, {}});
            Lot& lot = lots[it->second];
            Rect const r = shiftedRect(o, o.posX, o.posY);
            lot.byX.emplace_back(r.x, idx);
            lot.width = std::max(lot.width, r.w);
            if (own) owns.push_back({idx, static_cast<uint32_t>(it->second), r.x});
        }
        std::sort(owns.begin(), owns.end(), [](Own const& a, Own const& b) { return a.idx < b.idx; });
        for (Lot& lot : lots) std::sort(lot.byX.begin(), lot.byX.end());
    }

    // the rects are rounded to float a few times on their way
    static double roundingAt(double x) { return 1.0 + std::fabs(x) * 1e-6; }

    void MovedByX::place(Game const& g, Placed& at) const {
        World const& w = *g.world;
        at.shifts.resize(lots.size());
        for (size_t l = 0; l < lots.size(); ++l) {
            Obj const& first = w.objs[static_cast<size_t>(lots[l].first)];
            double x, y;
            groupPos(g, first, x, y);
            at.shifts[l] = x - first.posX;
        }
        bool const areas = w.hasAreaEffects && !g.trig.areaOffEmpty();
        at.entries = !owns.empty() && (areas || g.trig.pv || (g.trig.d && !g.trig.rd().objDyn.empty()));
        if (!at.entries) return;
        at.lo.resize(owns.size());
        at.hi.resize(owns.size());
        PSet const* const pset = psetOf(g);
        auto const& dyn = g.trig.rd().objDyn;
        size_t hint = 0;
        for (size_t n = 0; n < owns.size(); ++n) {
            Own const& own = owns[n];
            auto reaches = [&](double left, double right) {
                at.lo[n] = static_cast<float>(left - roundingAt(left));
                at.hi[n] = static_cast<float>(right + roundingAt(right));
            };
            size_t const i = static_cast<size_t>(own.idx);
            ObjDyn const* entry = nullptr;
            if (pset && bitOf(pset->objBits, own.idx)) {
                if (g.trig.pv) entry = g.trig.pv->dyn.find(own.idx);
            } else if (dyn.mayContain(own.idx)) {
                size_t const k = dyn.indexHint(own.idx, hint);
                if (k < dyn.size()) entry = &dyn.at(k).second;
            }
            Obj const& o = w.objs[i];
            bool const turned = entry && (entry->rotated || entry->scaled);
            if ((areas && w.areaTarget[i] && g.trig.areaOff().find(own.idx)) || (entry && entry->outerOb && !turned)) {
                at.lo[n] = -std::numeric_limits<float>::infinity();
                at.hi[n] = std::numeric_limits<float>::infinity();
            } else if (turned) {
                // whatever the angle, the box stays within half of its two sides around its middle, and that stays in its
                // first place until one of its groups moves
                double const half = 0.5 * (std::fabs((entry->scaled ? entry->sclX : o.scaleX) * o.width * o.sws) +
                                           std::fabs((entry->scaled ? entry->sclY : o.scaleY) * o.height * o.shs));
                bool const moved = g.trig.anyMotion() && trigObjMoved(g, o);
                double const middle = (moved ? entry->x : o.posX) + o.boxOffX;
                reaches(middle - half, middle + half);
            } else {
                double const left = own.left + (entry ? entry->x - o.posX : at.shifts[own.lot]);
                reaches(left, left + lots[own.lot].width);
            }
        }
    }

    auto MovedByX::placed(Game const& g) const -> Placed const& {
        static thread_local std::array<Placed, 64> recent;
        uint64_t const motionVer = g.trig.r().M().ver * 2 + (g.trig.anyMotion() ? 1 : 0);
        uint64_t const dynVer = g.trig.d ? g.trig.rd().ver : 0;
        uint64_t const playerVer = g.trig.pv ? g.trig.pv->ver : 0;
        uint64_t const name = mix64(mix64(mix64(mix64(serial, motionVer), dynVer), playerVer), reinterpret_cast<uintptr_t>(g.trig.areaOffP.get()));
        Placed& at = recent[static_cast<size_t>(name >> 58)];
        if (at.serial == serial && at.motionVer == motionVer && at.dynVer == dynVer && at.playerVer == playerVer && at.areas == g.trig.areaOffP) return at;
        at.serial = serial;
        at.motionVer = motionVer;
        at.dynVer = dynVer;
        at.playerVer = playerVer;
        at.areas = g.trig.areaOffP;
        place(g, at);
        return at;
    }

    void MovedByX::find(Game const& g, float lo, float hi, std::vector<int>& out) const {
        out.clear();
        if (lots.empty()) return;  // then the level may have no trigger state at all
        Placed const& at = placed(g);
        double const reach = roundingAt(std::max(std::fabs(lo), std::fabs(hi)));
        for (size_t l = 0; l < lots.size(); ++l) {
            Lot const& lot = lots[l];
            if (lot.own && at.entries) continue;
            double const margin = roundingAt(at.shifts[l]) + reach;
            double const to = hi - at.shifts[l] + margin;
            float const from = static_cast<float>(lo - at.shifts[l] - lot.width - margin);
            for (auto it = std::lower_bound(lot.byX.begin(), lot.byX.end(), std::make_pair(from, -1)); it != lot.byX.end() && it->first <= to; ++it)
                out.push_back(it->second);
        }
        if (at.entries) {
            float const left = static_cast<float>(lo - reach);
            float const right = static_cast<float>(hi + reach);
            for (size_t n = 0; n < owns.size(); ++n)
                if (at.hi[n] >= left && at.lo[n] <= right) out.push_back(owns[n].idx);
        }
        std::sort(out.begin(), out.end());
    }

    // m_lastPosition of the object, used by the physics for moving platform speed
    void trigLastPos(Game const& g, int idx, float& x, float& y) {
        World const& w = *g.world;
        if (w.hasAreaEffects && w.areaTarget[static_cast<size_t>(idx)]) {
            if (AreaOff const* off = areaOffFind(g, idx)) {
                bool const active = off->dx != 0.f || off->dy != 0.f || off->rot != 0.f || off->sclOn;
                if (active || off->pdx != 0.f || off->pdy != 0.f) {
                    double curX, curY;
                    realPosBase(g, idx, curX, curY);
                    if (active && w.frameStartOf(g.tick) == 0) {
                        x = static_cast<float>(curX + static_cast<double>(off->dx));
                        y = static_cast<float>(curY + static_cast<double>(off->dy));
                        return;
                    }
                    double startX, startY;
                    if (auto* entry = dynOf(g, idx)) {
                        if (entry->stamp == tickStamp(g)) {
                            startX = static_cast<double>(entry->lastX);
                            startY = static_cast<double>(entry->lastY);
                        } else {
                            startX = entry->x;
                            startY = entry->y;
                        }
                    } else if (objAt(g, idx).kfOpt) {
                        startX = curX;
                        startY = curY;
                    } else
                        groupStartPos(g, objAt(g, idx), startX, startY);
                    if (!active && startX == curX && startY == curY) {
                        x = static_cast<float>(curX);
                        y = static_cast<float>(curY);
                        return;
                    }
                    x = static_cast<float>(startX + static_cast<double>(off->pdx));
                    y = static_cast<float>(startY + static_cast<double>(off->pdy));
                    return;
                }
            }
        }
        if (auto* entry = dynOf(g, idx)) {
            x = entry->lastX;
            y = entry->lastY;
            return;
        }
        double prevX, prevY;
        groupPrevPos(g, objAt(g, idx), prevX, prevY);
        x = static_cast<float>(prevX);
        y = static_cast<float>(prevY);
    }

    // position of the object node: start of the current tick, area offset included
    void trigNodePos(Game const& g, int idx, float& x, float& y) {
        float areaX = 0.f;
        float areaY = 0.f;
        if (auto* off = trigAreaOff(g, idx)) {
            areaX = off->dx;
            areaY = off->dy;
        }
        if (auto* entry = dynOf(g, idx)) {
            if (entry->stamp == tickStamp(g)) {
                x = entry->lastX;
                y = entry->lastY;
            } else {
                x = static_cast<float>(entry->x);
                y = static_cast<float>(entry->y);
            }
            x += areaX;
            y += areaY;
            return;
        }
        double startX, startY;
        groupStartPos(g, objAt(g, idx), startX, startY);
        x = static_cast<float>(startX) + areaX;
        y = static_cast<float>(startY) + areaY;
    }

    // grid cell where the object is stored (gcx, gcy) and cell where it really is (ccx, ccy)
    void trigAreaCells(Game const& g, int idx, int& gcx, int& gcy, int& ccx, int& ccy) {
        World const& w = *g.world;
        if (isPO(g, idx)) {
            double storedX, storedY;
            groupPosCanon(g, objAt(g, idx), storedX, storedY);
            gcx = World::cellOf(storedX);
            gcy = w.cellYOf(storedY);
            ObjDyn const* entry = g.trig.pv ? g.trig.pv->dyn.find(idx) : nullptr;
            double x, y;
            if (entry && !std::binary_search(g.trig.pv->afObjs.begin(), g.trig.pv->afObjs.end(), idx)) {
                x = entry->secX;
                y = entry->secY;
            } else
                trigRealPos(g, idx, x, y);
            ccx = World::cellOf(x);
            ccy = w.cellYOf(y);
            return;
        }
        double storedX, storedY, x, y;
        if (auto* entry = dynOf(g, idx)) {
            storedX = entry->secX;
            storedY = entry->secY;
            x = entry->x;
            y = entry->y;
        } else {
            groupPosCanon(g, objAt(g, idx), storedX, storedY);
            x = storedX;
            y = storedY;
        }
        gcx = World::cellOf(storedX);
        gcy = w.cellYOf(storedY);
        if (auto* off = trigAreaOff(g, idx)) {
            x += static_cast<double>(off->dx);
            y += static_cast<double>(off->dy);
        }
        ccx = World::cellOf(x);
        ccy = w.cellYOf(y);
    }

    // computes the area cells of an object using a hint
    void trigAreaCellsHint(Game const& g, int idx, int& gcx, int& gcy, int& ccx, int& ccy, AreaCellsHint& hint) {
        World const& w = *g.world;
        if (isPO(g, idx) || tl_areaWork.owner == &g.trig) {
            trigAreaCells(g, idx, gcx, gcy, ccx, ccy);
            return;
        }
        ObjDyn const* entry = nullptr;
        if (w.mayHaveDyn[static_cast<size_t>(idx)]) {
            dynDep(2);
            fyCheck(idx, 6);
            auto const& map = g.trig.rd().objDyn;
            if (map.mayContain(idx)) {
                size_t const k = map.indexHint(idx, hint.dyn);
                if (k < map.size()) entry = &map.at(k).second;
            }
        }
        double storedX, storedY, x, y;
        if (entry) {
            storedX = entry->secX;
            storedY = entry->secY;
            x = entry->x;
            y = entry->y;
        } else {
            groupPosCanon(g, objAt(g, idx), storedX, storedY);
            x = storedX;
            y = storedY;
        }
        gcx = World::cellOf(storedX);
        gcy = w.cellYOf(storedY);
        if (w.hasAreaEffects && w.areaTarget[static_cast<size_t>(idx)] && !g.trig.areaOffEmpty()) {
            auto const& map = g.trig.areaOff();
            if (map.mayContain(idx)) {
                size_t const k = map.indexHint(idx, hint.off);
                if (k < map.items.size()) {
                    AreaOff const& off = map.items[k].second;
                    if (!(off.dx == 0.f && off.dy == 0.f && off.rot == 0.f && !off.sclOn)) {
                        x += static_cast<double>(off.dx);
                        y += static_cast<double>(off.dy);
                    }
                }
            }
        }
        ccx = World::cellOf(x);
        ccy = w.cellYOf(y);
    }

    // current scale of the object, returns true if it comes from a trigger
    bool trigScaleAbs(Game const& g, int idx, float& sx, float& sy) {
        Obj const& o = objAt(g, idx);
        sx = o.scaleX;
        sy = o.scaleY;
        bool any = false;
        if (auto* entry = dynOf(g, idx))
            if (entry->scaled) {
                sx = entry->sclX;
                sy = entry->sclY;
                any = true;
            }
        if (auto* off = trigAreaOff(g, idx))
            if (off->sclOn) {
                sx = off->sx;
                sy = off->sy;
                any = true;
            }
        return any;
    }

    void trigMarkSideEffect() { tl_sideEffect = true; }

    // getScalePosDelta of the game: half the box size change since the scale was last saved
    void trigScalePosDelta(Game const& g, int idx, float& dx, float& dy) {
        dx = 0.f;
        dy = 0.f;
        if (!g.trig.on || idx < 0) return;
        ObjDyn const* entry = dynOf(g, idx);
        AreaOff const* off = nullptr;
        if (World const& w = *g.world; w.hasAreaEffects && w.areaTarget[static_cast<size_t>(idx)]) {
            off = areaOffFind(g, idx);
            if (off && !off->sclOn && !off->psclOn) off = nullptr;
        }
        if (!off && (!entry || !entry->scaled)) return;
        Obj const& o = objAt(g, idx);
        Rect const rect = trigRect(g, idx);
        float width = rect.w;
        float height = rect.h;
        if (o.rotationAligned) std::swap(width, height);
        float scaleX, scaleY, prevScaleX, prevScaleY;
        if (off) {
            trigScaleAbs(g, idx, scaleX, scaleY);
            bool const dynScaled = entry && entry->scaled;
            if (dynScaled && entry->tStamp == tickStamp(g)) {
                prevScaleX = entry->cSclX;
                prevScaleY = entry->cSclY;
            } else if (off->psclOn) {
                prevScaleX = off->psx;
                prevScaleY = off->psy;
            } else {
                prevScaleX = dynScaled ? entry->sclX : o.scaleX;
                prevScaleY = dynScaled ? entry->sclY : o.scaleY;
            }
        } else {
            scaleX = entry->sclX;
            prevScaleX = entry->cSclX;
            scaleY = entry->sclY;
            prevScaleY = entry->cSclY;
        }
        if (static_cast<int>(scaleX * 10000.f) != static_cast<int>(prevScaleX * 10000.f)) {
            dx = (width - (width / scaleX) * prevScaleX) * 0.5f;
        }
        if (static_cast<int>(scaleY * 10000.f) != static_cast<int>(prevScaleY * 10000.f)) {
            dy = (height - (height / scaleY) * prevScaleY) * 0.5f;
        }
        if (o.rotationAligned) std::swap(dx, dy);
    }

    // rotation added by triggers, in degrees
    float trigRotation(Game const& g, int idx) {
        float rot = 0.f;
        if (auto* entry = dynOf(g, idx)) rot = entry->rotAcc;
        if (auto* off = trigAreaOff(g, idx)) rot += off->rot;
        return rot;
    }

    bool trigAreaTouched(Game const& g, int idx) {
        if (trigAreaOff(g, idx)) return true;
        if (!g.trig.on || g.trig.areaOffEmpty()) return false;
        AreaOff const* off = g.trig.areaOff().find(idx);
        return off && off->touched;
    }

    // true if a trigger rotated the object (or it must use its oriented box)
    bool trigRotated(Game const& g, int idx) {
        if (auto* off = trigAreaOff(g, idx))
            if (off->rot != 0.f) return true;
        if (auto* entry = dynOf(g, idx)) return entry->rotated || entry->outerOb;
        return false;
    }

    // true if the group isn't turned off by a toggle
    bool trigGroupOn(Game const& g, int group) { return groupEnabled(g, group); }

    // item counter value, 0 when triggers aren't simulated
    int trigItemValue(Game const& g, int item) { return g.trig.on ? countForItem(g, item) : 0; }

    // true if one of the object's groups is turned off
    bool trigGroupDisabled(Game const& g, Obj const& o) {
        TrigHeavy const& heavy = g.trig.r();
        if (!o.toggleable || (o.groupBloom & heavy.offBloom) == 0) return false;
        for (short gr : g.world->groupsOf(o))
            if (gr >= 0 && offBit(heavy, gr)) return true;
        return false;
    }

    // true if the object was moved
    bool trigObjMoved(Game const& g, Obj const& o) {
        if (o.linkedMove) return true;
        auto const& bits = g.trig.r().M().movedGroups;
        if (bits.empty()) return false;
        for (short gr : g.world->groupsOf(o)) {
            if (gr < 0) continue;
            size_t const word = static_cast<size_t>(gr) >> 6;
            if (word < bits.size() && ((bits[word] >> (gr & 63)) & 1u)) return true;
        }
        return false;
    }

    // grid cell changed by moves, nullptr if it's still the static one
    std::vector<int> const* trigCell(Game const& g, int cx, int cy) {
        auto* cell = g.trig.r().M().cellOv.find(World::cellKey(cx, cy));
        return (cell && cell->v) ? &cell->v->v : nullptr;
    }

    // true if the object can be hit, collected or triggered by the player
    static bool isMovedGameplay(Obj const& o) {
        return !(o.type == Decoration || o.trigger || o.type == Modifier || o.type == CollisionObject || o.cls == 1);
    }

    // true if the object counts as gameplay, is on and has a rect of normal size, which is returned
    static bool movedGameplayRect(Game& g, int idx, Rect& rect) {
        if (!isMovedGameplay(g.world->objs[static_cast<size_t>(idx)])) return false;
        GObj const view = g.obj(idx);
        if (view.disabled()) return false;
        rect = view.getObjectRect();
        return !(rect.w >= 3000.f || rect.h >= 3000.f);
    }

    // true if an object of areaMoved that counts as gameplay touches the box. The bounds of those that don't follow the
    // player are shared by the states of a tick with the same trigger state
    static bool areaMovedHit(Game& g, Rect const& box) {
        TrigState const& T = g.trig;
        auto hitOne = [&](int idx) {
            Rect rect;
            return movedGameplayRect(g, idx, rect) && intersectsRect(box, rect);
        };
        if ((g_noShare & 1) || T.areaMoved.size() < 16 || g.rotOvN) return std::any_of(T.areaMoved.begin(), T.areaMoved.end(), hitOne);

        struct Entry {
            std::array<uint64_t, 3> state;
            // held so that the address stays unique while the entry lives
            std::shared_ptr<PSet const> playerSet;
            std::vector<int> moved;
            std::vector<int> own;
            std::vector<float> lox, hix, loy, hiy;

            // same test as intersectsRect
            bool hit(Rect const& b) const {
                float const x0 = getMinX(b), x1 = getMaxX(b), y0 = getMinY(b), y1 = getMaxY(b);
                constexpr size_t kBlock = 64;
                for (size_t from = 0; from < lox.size(); from += kBlock) {
                    size_t const to = std::min(from + kBlock, lox.size());
                    unsigned any = 0;
                    for (size_t i = from; i < to; ++i)
                        any |= static_cast<unsigned>(!(x1 < lox[i])) & static_cast<unsigned>(!(hix[i] < x0)) &
                               static_cast<unsigned>(!(y1 < loy[i])) & static_cast<unsigned>(!(hiy[i] < y0));
                    if (any) return true;
                }
                return false;
            }
        };
        struct Memo {
            int stamp = -1;
            WKey w;
            std::vector<Entry> e;
            KeySlotTable<10> idx;
        };
        static thread_local Memo memo;
        int const now = tickStamp(g);
        if (memo.stamp != now || memo.w != g.world) {
            memo.stamp = now;
            memo.w = g.world;
            memo.e.clear();
            memo.idx.clear();
        }
        PSet const* const playerSet = psetOf(g);
        std::array<uint64_t, 3> const state{T.areaVer, trigHeavyHash(T.r()), T.d ? trigDynHash(*T.d) : 0u};
        uint64_t key = T.areaMoved.size();
        for (uint64_t v : state) key = mix64(key, v);
        int found = memo.idx.find(key, [&](int i) {
            Entry const& e = memo.e[static_cast<size_t>(i)];
            return e.state == state && e.playerSet.get() == playerSet && e.moved == T.areaMoved;
        });
        if (found < 0) {
            if (memo.e.size() >= 512) return std::any_of(T.areaMoved.begin(), T.areaMoved.end(), hitOne);
            Entry e{state, playerSet ? T.h->mo->pset : nullptr, T.areaMoved, {}, {}, {}, {}, {}};
            for (int idx : T.areaMoved) {
                Rect rect;
                if (playerSet && bitOf(playerSet->objBits, idx)) {
                    if (isMovedGameplay(g.world->objs[static_cast<size_t>(idx)])) e.own.push_back(idx);
                } else if (movedGameplayRect(g, idx, rect)) {
                    e.lox.push_back(getMinX(rect));
                    e.hix.push_back(getMaxX(rect));
                    e.loy.push_back(getMinY(rect));
                    e.hiy.push_back(getMaxY(rect));
                }
            }
            found = static_cast<int>(memo.e.size());
            memo.idx.add(key, found);
            memo.e.push_back(std::move(e));
        }
        Entry const& entry = memo.e[static_cast<size_t>(found)];
        bool const result = entry.hit(box) || std::any_of(entry.own.begin(), entry.own.end(), hitOne);
        if (debugOptions().memoCheck && result != std::any_of(T.areaMoved.begin(), T.areaMoved.end(), hitOne)) {
            static thread_local int reportCount = 0;
            if (reportCount++ < 20) std::fprintf(stderr, "[moved memo] MISMATCH tick %d x %.2f y %.2f\n", g.tick, g.p1.x, g.p1.y);
        }
        return result;
    }

    // true if a moved gameplay object touches the box
    bool trigMovedGameplayIn(Game& g, float x0, float x1, float y0, float y1) {
        if (!g.trig.on || !g.trig.h) return false;
        World const& w = *g.world;
        Rect const box{x0, y0, x1 - x0, y1 - y0};
        if (areaMovedHit(g, box)) return true;
        auto const& overrides = g.trig.r().M().cellOv;
        int const cx0 = std::max(0, World::cellOfF(x0) - 1);
        int const cx1 = World::cellOfF(x1) + 1;
        int const cy0 = std::max(0, w.cellYOfF(y0) - 1);
        int const cy1 = w.cellYOfF(y1) + 1;
        for (auto it = overrides.from(World::cellKey(cx0, 0)); it != overrides.end() && it->first <= World::cellKey(cx1, 4095); ++it) {
            int const cy = it->first % 4096;
            if (cy < cy0 || cy > cy1 || !it->second.v) continue;
            for (int idx : it->second.v->v) {
                Rect rect;
                if (movedGameplayRect(g, idx, rect) && intersectsRect(box, rect)) return true;
            }
        }
        return false;
    }

}
