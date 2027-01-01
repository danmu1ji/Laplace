// How the game draws an object at the edge of the screen (enter and exit effects) and after scale triggers. Only objects
// with a hitbox off their centre need it: the game works their offset out from the drawn object, once.

#include <algorithm>
#include <cmath>
#include "gd.hpp"
#include "triggers.hpp"
#include "triggers_internal.hpp"

namespace ap::sim {
    using namespace trigger_impl;

    namespace {
        constexpr float kEdgeZone = 70.f;      // width of the built-in effects
        constexpr float kRingScale = 1.2f;     // RingObject::setRScale(1), portals are rings too
        constexpr float kVisibleMargin = 40.f;
        enum EnterKind { kPlain = 0, kScaleIn = 1, kScaleOut = 2, kCustom = 3 };

        int enterKey(int channel, bool right) { return channel * 2 + (right ? 1 : 0); }

        int channelOf(World const& w, Obj const& trigger) {
            auto const* ext = w.extOf(trigger);
            return ext ? static_cast<int>(ext->num(344)) : 0;
        }

        struct Screen {
            float left, width;
        };

        Screen screenOf(Game const& g) {
            float const width = (g.world->winW > 0.f ? g.world->winW : 569.f) / std::max(g.cameraZoom, 0.1f);
            return {g.cam.on ? g.cam.px : g.p1.x - width * 0.5f + 75.f, width};
        }

        // 0 at the edge the object is closer to, 1 from kEdgeZone on
        float edgeShare(Screen const& screen, float x, bool right) {
            float const inside = right ? screen.width + screen.left - x : x - screen.left;
            return std::clamp(inside / kEdgeZone, 0.f, 1.f);
        }

        Point customScale(Game const& g, Obj const& o, Screen const& screen, float x, bool right) {
            World const& w = *g.world;
            auto randomOf = [&](int k) {
                return o.areaRi >= 0 && static_cast<size_t>(o.areaRi + k) < w.areaRand.size() ? w.areaRand[static_cast<size_t>(o.areaRi + k)] : 0.f;
            };
            Point scale{1.f, 1.f};
            for (int entry : g.enterCustom) {
                Obj const& trigger = w.objs[static_cast<size_t>(entry >> 1)];
                if (((entry & 1) != 0) != right || trigger.id != ObjId::EnterScaleTrigger || channelOf(w, trigger) != o.enterChannel) continue;
                auto const* ext = w.extOf(trigger);
                if (!ext) continue;
                auto num = [&](int key) { return static_cast<float>(ext->num(key)); };
                auto whole = [&](int key) { return static_cast<float>(static_cast<int>(ext->num(key))); };
                float const edge = right ? screen.left + screen.width : screen.left;
                float const distance = (x - (edge + whole(220)) + whole(221) * randomOf(1)) * (right ? -1.f : 1.f);
                float const value = areaValueFromDist(distance, static_cast<int>(whole(223) * randomOf(0) + whole(222)), num(282));
                if (!(value < 1.f)) continue;
                float const toX = randomOf(12) * num(234) + num(233);
                float const toY = randomOf(13) * num(236) + num(235);
                if (toX == 0.f && toY == 0.f) continue;
                float const rate = static_cast<float>(static_cast<int>(num(243) * 100.f)) / 100.f;
                float const left = 1.f - areaEase(value, static_cast<int>(ext->num(242)), rate);
                scale.x *= (toX - 1.f) * left + 1.f;
                scale.y *= (toY - 1.f) * left + 1.f;
            }
            return scale;
        }

        void stopCustom(Game& g, int channel, bool right, int effect) {
            World const& w = *g.world;
            auto& list = g.enterCustom;
            bool found = false;
            std::erase_if(list, [&](int entry) {
                Obj const& trigger = w.objs[static_cast<size_t>(entry >> 1)];
                if (((entry & 1) != 0) != right || channelOf(w, trigger) != channel) return false;
                if (effect == 0) return true;
                if (found || static_cast<int>(w.extOf(trigger)->num(225)) != effect) return false;
                return found = true;
            });
        }
    }

    Point drawnScale(Game const& g, GObj object) {
        Obj const& o = *object.o;
        bool const portal = o.type == TeleportPortal && object.trig();
        if (portal && trigAreaOff(g, object.index)) return {kRingScale, kRingScale};
        bool const* larger = portal ? g.drawnLarger.find(object.index) : nullptr;
        if (larger && *larger) return {kRingScale, kRingScale};
        if (!o.ignoreEnter && !g.enterEffect.items.empty()) {
            Screen const screen = screenOf(g);
            float const x = object.getPosition().x;
            bool const right = x > screen.left + screen.width * 0.5f;
            int const* kind = g.enterEffect.find(enterKey(o.enterChannel, right));
            if (kind && *kind == kCustom) return customScale(g, o, screen, x, right);
            float const share = edgeShare(screen, x, right);
            if (share < 1.f) {
                float const scale = !kind || *kind == kPlain ? 1.f : *kind == kScaleIn ? share : (1.f - share) * 0.75f + 1.f;
                return {scale, scale};
            }
        }
        return larger ? Point{kRingScale, kRingScale} : Point{1.f, 1.f};
    }

    void fireEnterEffect(Game& g, int idx) {
        World const& w = *g.world;
        Obj const& o = w.objs[static_cast<size_t>(idx)];
        auto const* ext = w.extOf(o);
        int const sides = ext ? static_cast<int>(ext->num(217)) : 0;  // 0 both, 1 enter (right), 2 exit (left)
        int const effect = ext ? static_cast<int>(ext->num(225)) : 0;
        int const channel = channelOf(w, o);
        for (bool right : {true, false}) {
            if (sides != 0 && sides != (right ? 1 : 2)) continue;
            int const key = enterKey(channel, right);
            if (o.id == ObjId::EnterStopTrigger) {
                stopCustom(g, channel, right, effect);
                if (std::none_of(g.enterCustom.begin(), g.enterCustom.end(), [&](int entry) {
                        return ((entry & 1) != 0) == right && channelOf(w, w.objs[static_cast<size_t>(entry >> 1)]) == channel;
                    }))
                    g.enterEffect[key] = kPlain;
            } else if (o.id >= 3017) {
                if (effect > 0) stopCustom(g, channel, right, effect);
                g.enterEffect[key] = kCustom;
                g.enterCustom.push_back(idx * 2 + (right ? 1 : 0));
            } else {
                stopCustom(g, channel, right, 0);
                g.enterEffect[key] = o.id == ObjId::EnterScaleIn ? kScaleIn : o.id == ObjId::EnterScaleOut ? kScaleOut : kPlain;
            }
        }
    }

    void scaledNow(Game& g, int idx) {
        World const& w = *g.world;
        if (!w.anyOffsetVaries || !w.offsetVaries[static_cast<size_t>(idx)] || w.objs[static_cast<size_t>(idx)].type != TeleportPortal || g.offsetShift.find(idx)) return;
        trigMarkSideEffect();
        g.drawnLarger[idx] = true;
    }

    void updateDrawnPortals(Game& g) {
        Screen const screen = screenOf(g);
        float const step = std::fabs(g.p1.x - g.p1.lastX) * 2.f;  // the edge effect ends two ticks after the edge zone
        auto& items = g.drawnLarger.items;
        std::erase_if(items, [&](auto& entry) {
            entry.second = false;
            GObj const object = g.obj(entry.first);
            Obj const& o = *object.o;
            float const x = object.getRealPosition().x;
            bool const right = x > screen.left + screen.width * 0.5f;
            if (o.ignoreEnter) return x > screen.left + screen.width + kVisibleMargin;
            int const* kind = g.enterEffect.find(enterKey(o.enterChannel, right));
            if (kind && *kind == kCustom) return true;
            return edgeShare(screen, right ? x + step : x - step, right) < 1.f;
        });
        g.drawnLarger.bloom.clear();
        for (auto const& entry : items) g.drawnLarger.bloom.set(FlatMap<int, bool>::bloomHash(entry.first));
    }
}
