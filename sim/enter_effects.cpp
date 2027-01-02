// How the game draws an object at the edge of the screen (enter and exit effects) and after scale triggers. Only objects
// with a hitbox off their centre need it: the game works their offset out from the drawn object, once.

#include <algorithm>
#include <cmath>
#include <utility>
#include "gd.hpp"
#include "triggers.hpp"
#include "triggers_internal.hpp"

namespace ap::sim {
    using namespace trigger_impl;

    namespace {
        constexpr float kEdgeZone = 70.f;      // width of the built-in effects
        constexpr float kRingScale = 1.2f;     // RingObject::setRScale(1), portals are rings too
        enum EnterKind { kPlain = 0, kScaleIn = 1, kScaleOut = 2, kCustom = 3 };

        int enterKey(int channel, bool right) { return channel * 2 + (right ? 1 : 0); }

        int propOf(World const& w, Obj const& trigger, int key) {
            auto const* ext = w.extOf(trigger);
            return ext ? static_cast<int>(ext->num(key)) : 0;
        }

        int channelOf(World const& w, Obj const& trigger) { return propOf(w, trigger, 344); }

        struct Screen {
            float left, width, bottom, height;

            // the game only updates objects whose picture touches the screen (GJBaseGameLayer::preUpdateVisibility), and
            // none of a group that is switched off
            bool shows(Game const& g, GObj object, Point pos) const {
                if (object.disabled()) return false;
                if (height <= 0.f) return true;
                Obj const& o = *object.o;
                float scaleX = o.scaleX;
                float scaleY = o.scaleY;
                if (object.trig()) trigScaleAbs(g, object.index, scaleX, scaleY);
                float halfW = (o.texW > 0.f ? o.texW : std::max(30.f, o.width)) * std::fabs(scaleX) * 0.5f;
                float halfH = (o.texH > 0.f ? o.texH : std::max(30.f, o.height)) * std::fabs(scaleY) * 0.5f;
                if (o.rotationAligned)
                    std::swap(halfW, halfH);
                else if (std::fmod(std::fabs(o.rotX), 180.f) != 0.f)
                    halfW = halfH = std::hypot(halfW, halfH);
                return pos.x + halfW >= left && pos.x - halfW <= left + width && pos.y + halfH >= bottom && pos.y - halfH <= bottom + height;
            }
        };

        // without a simulated camera: where it is when it follows the player, and no height
        Screen screenOf(Game const& g) {
            float const zoom = std::max(g.cameraZoom, 0.1f);
            float const winW = g.world->winW > 0.f ? g.world->winW : 569.f;
            if (!g.cam.on) return {g.p1.x - (winW * 0.5f - 75.f) / zoom, winW / zoom, 0.f, 0.f};
            return {g.cam.px, winW / zoom, g.cam.py, (g.world->winH > 0.f ? g.world->winH : 320.f) / zoom};
        }

        // 0 at the edge the object is closer to, 1 from kEdgeZone on
        float edgeShare(Screen const& screen, float x, bool right) {
            float const inside = right ? screen.width + screen.left - x : x - screen.left;
            return std::clamp(inside / kEdgeZone, 0.f, 1.f);
        }

        Drawn customEffect(Game const& g, Obj const& o, Screen const& screen, float x, bool right) {
            World const& w = *g.world;
            auto randomOf = [&](int k) {
                return o.areaRi >= 0 && static_cast<size_t>(o.areaRi + k) < w.areaRand.size() ? w.areaRand[static_cast<size_t>(o.areaRi + k)] : 0.f;
            };
            Drawn drawn;
            for (int entry : g.enterCustom) {
                Obj const& trigger = w.objs[static_cast<size_t>(entry >> 1)];
                if (((entry & 1) != 0) != right || (trigger.id != ObjId::EnterScaleTrigger && trigger.id != ObjId::EnterRotateTrigger) || channelOf(w, trigger) != o.enterChannel) continue;
                auto const* ext = w.extOf(trigger);
                if (!ext) continue;
                auto num = [&](int key) { return static_cast<float>(ext->num(key)); };
                auto whole = [&](int key) { return static_cast<float>(static_cast<int>(ext->num(key))); };
                float const edge = right ? screen.left + screen.width : screen.left;
                float const distance = (x - (edge + whole(220)) + whole(221) * randomOf(1)) * (right ? -1.f : 1.f);
                float const value = areaValueFromDist(distance, static_cast<int>(whole(223) * randomOf(0) + whole(222)), num(282));
                if (!(value < 1.f)) continue;
                float const rate = static_cast<float>(static_cast<int>(num(243) * 100.f)) / 100.f;
                float const left = 1.f - areaEase(value, static_cast<int>(ext->num(242)), rate);
                if (trigger.id == ObjId::EnterRotateTrigger) {
                    if (drawn.turn == 0.f) drawn.turn = 1.f;  // the game's sum starts at one degree, not at 0
                    drawn.turn += (randomOf(18) * num(271) + num(270)) * left;
                    continue;
                }
                float const toX = randomOf(12) * num(234) + num(233);
                float const toY = randomOf(13) * num(236) + num(235);
                if (toX == 0.f && toY == 0.f) continue;
                drawn.scaleX *= (toX - 1.f) * left + 1.f;
                drawn.scaleY *= (toY - 1.f) * left + 1.f;
            }
            return drawn;
        }

        void stopCustom(Game& g, int channel, bool right, int effect) {
            World const& w = *g.world;
            auto& list = g.enterCustom;
            bool found = false;
            std::erase_if(list, [&](int entry) {
                Obj const& trigger = w.objs[static_cast<size_t>(entry >> 1)];
                if (((entry & 1) != 0) != right || channelOf(w, trigger) != channel) return false;
                if (effect == 0) return true;
                if (found || propOf(w, trigger, 225) != effect) return false;
                return found = true;
            });
        }
    }

    Drawn drawnNow(Game const& g, GObj object) {
        Obj const& o = *object.o;
        bool const portal = o.type == TeleportPortal && object.trig();
        if (portal && trigAreaTouched(g, object.index)) return {kRingScale, kRingScale};
        DrawnLarger const* larger = portal ? g.drawnLarger.find(object.index) : nullptr;
        if (larger && *larger == DrawnLarger::Now) return {kRingScale, kRingScale};
        if (!o.ignoreEnter && !g.enterEffect.items.empty()) {
            Screen const screen = screenOf(g);
            Point const pos = object.getPosition();
            float const x = pos.x;
            bool const right = x > screen.left + screen.width * 0.5f;
            bool const shown = screen.shows(g, object, pos);
            int const* kind = g.enterEffect.find(enterKey(o.enterChannel, right));
            if (shown && kind && *kind == kCustom) return customEffect(g, o, screen, x, right);
            float const share = edgeShare(screen, x, right);
            if (shown && share < 1.f) {
                float const scale = !kind || *kind == kPlain ? 1.f : *kind == kScaleIn ? share : (1.f - share) * 0.75f + 1.f;
                return {scale, scale};
            }
        }
        return larger ? Drawn{kRingScale, kRingScale} : Drawn{};
    }

    void fireEnterEffect(Game& g, int idx) {
        World const& w = *g.world;
        Obj const& o = w.objs[static_cast<size_t>(idx)];
        int const sides = propOf(w, o, 217);  // 0 both, 1 enter (right), 2 exit (left)
        int const effect = propOf(w, o, 225);
        int const channel = channelOf(w, o);
        for (bool right : {true, false}) {
            if (sides != 0 && sides != (right ? 1 : 2)) continue;
            int const key = enterKey(channel, right);
            if (o.id == ObjId::EnterStopTrigger) {
                // stops custom effects only, a built-in one goes on
                auto const running = [&] {
                    return std::any_of(g.enterCustom.begin(), g.enterCustom.end(), [&](int entry) {
                        return ((entry & 1) != 0) == right && channelOf(w, w.objs[static_cast<size_t>(entry >> 1)]) == channel;
                    });
                };
                if (!running()) continue;
                stopCustom(g, channel, right, effect);
                if (!running()) g.enterEffect[key] = kPlain;
            } else if (o.id >= 3017) {
                g.enterEffect[key] = kCustom;
                if (effect > 0) {
                    auto const running = std::find_if(g.enterCustom.begin(), g.enterCustom.end(), [&](int entry) {
                        Obj const& other = w.objs[static_cast<size_t>(entry >> 1)];
                        return ((entry & 1) != 0) == right && channelOf(w, other) == channel && propOf(w, other, 225) == effect;
                    });
                    if (running != g.enterCustom.end()) {
                        // the same kind goes on with the settings it started with
                        if (w.objs[static_cast<size_t>(*running >> 1)].id == o.id) continue;
                        g.enterCustom.erase(running);
                    }
                }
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
        g.drawnLarger[idx] = DrawnLarger::Now;
    }

    void updateDrawnPortals(Game& g) {
        Screen const screen = screenOf(g);
        float const step = std::fabs(g.p1.x - g.p1.lastX) * 2.f;  // the edge effect ends two ticks after the edge zone
        auto& items = g.drawnLarger.items;
        std::erase_if(items, [&](auto& entry) {
            DrawnLarger const before = std::exchange(entry.second, DrawnLarger::Stays);
            GObj const object = g.obj(entry.first);
            Obj const& o = *object.o;
            Point const pos = object.getRealPosition();
            float const x = pos.x;
            bool const right = x > screen.left + screen.width * 0.5f;
            if (!screen.shows(g, object, pos)) {
                entry.second = DrawnLarger::Unseen;
                return false;
            }
            if (o.ignoreEnter) return before == DrawnLarger::Unseen;
            int const* kind = g.enterEffect.find(enterKey(o.enterChannel, right));
            if (kind && *kind == kCustom) return true;
            return edgeShare(screen, right ? x + step : x - step, right) < 1.f;
        });
        g.drawnLarger.bloom.clear();
        for (auto const& entry : items) g.drawnLarger.bloom.set(FlatMap<int, DrawnLarger>::bloomHash(entry.first));
    }
}
