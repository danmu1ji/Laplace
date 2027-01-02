// Measures how much each press of a path can move in time and centers it in its window.

#include "thread.hpp"
#include "robust.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>

#include "triggers.hpp"
#include "camera.hpp"
#include "swift.hpp"

namespace ap::sim {

    namespace {
        struct Seg {
            int bit;
            int a;
            int b;
        };

        // the drawn angle of a wave takes seconds to forget another way in. This close (in degrees) is good enough where a
        // plan ends; before that the angle has to become the same, as a rotated portal can be touched a tick earlier
        bool sameAngle(Player const& p, Player const& q) {
            return p.rotation == q.rotation || (p.isDart && q.isDart && std::fabs(p.rotation - q.rotation) < 0.002f);
        }

        // exact compare of the player fields that decide what happens next
        bool samePlayer(Player const& p, Player const& q) {
            if (p.x != q.x || p.y != q.y || p.lastX != q.lastX || p.lastY != q.lastY ||
                p.yVelocity != q.yVelocity || p.playerSpeed != q.playerSpeed ||
                p.speedMultiplier != q.speedMultiplier || p.yStart != q.yStart || p.gravity != q.gravity ||
                p.gravityMod != q.gravityMod || p.vehicleSize != q.vehicleSize ||
                p.hitboxSize != q.hitboxSize || p.width != q.width || p.height != q.height ||
                p.scaleX != q.scaleX || p.scaleY != q.scaleY ||
                p.spriteWidthScale != q.spriteWidthScale || p.spriteHeightScale != q.spriteHeightScale ||
                p.accelerationOrSpeed != q.accelerationOrSpeed || p.fallSpeed != q.fallSpeed ||
                p.yVelocityRelated3 != q.yVelocityRelated3 || p.yVelocityRelated != q.yVelocityRelated ||
                p.groundYVelocity != q.groundYVelocity || p.yVelocityBeforeSlope != q.yVelocityBeforeSlope ||
                p.currentSlopeYVelocity != q.currentSlopeYVelocity || p.slopeRotation != q.slopeRotation ||
                p.snapDistance != q.snapDistance || p.maybeReverseSpeed != q.maybeReverseSpeed ||
                p.maybeReverseAcceleration != q.maybeReverseAcceleration)
                return false;
            if (p.isShip != q.isShip || p.isBird != q.isBird || p.isBall != q.isBall || p.isDart != q.isDart ||
                p.isRobot != q.isRobot || p.isSpider != q.isSpider || p.isSwing != q.isSwing ||
                p.isUpsideDown != q.isUpsideDown || p.isGoingLeft != q.isGoingLeft ||
                p.isSideways != q.isSideways || p.isPlatformer != q.isPlatformer ||
                p.isOnGround != q.isOnGround || p.isOnGround2 != q.isOnGround2 ||
                p.isOnGround3 != q.isOnGround3 || p.isOnGround4 != q.isOnGround4 ||
                p.isOnSlope != q.isOnSlope || p.wasOnSlope != q.wasOnSlope ||
                p.isCollidingWithSlope != q.isCollidingWithSlope || p.slopeVelocity != q.slopeVelocity ||
                p.slopeAngle != q.slopeAngle || p.slopeAngleRadians != q.slopeAngleRadians ||
                p.slopeStartTime != q.slopeStartTime || p.slopeEndTime != q.slopeEndTime ||
                p.slopeFlipGravityRelated != q.slopeFlipGravityRelated ||
                p.isCurrentSlopeTop != q.isCurrentSlopeTop ||
                p.maybeUpsideDownSlope != q.maybeUpsideDownSlope ||
                p.slopeSlidingMaybeRotated != q.slopeSlidingMaybeRotated ||
                p.unk_584 != q.unk_584 || p.unk3d0 != q.unk3d0 || p.blackOrbRelated != q.blackOrbRelated ||
                p.unk3e0 != q.unk3e0 || p.unk3e1 != q.unk3e1 || p.maybeSlidingTime != q.maybeSlidingTime ||
                p.collidingWithSlopeId != q.collidingWithSlopeId)
                return false;
            if (p.jumpBuffered != q.jumpBuffered || p.stateRingJump != q.stateRingJump ||
                p.wasJumpBuffered != q.wasJumpBuffered || p.wasRobotJump != q.wasRobotJump ||
                p.stateJumpBuffered != q.stateJumpBuffered || p.stateRingJump2 != q.stateRingJump2 ||
                p.touchedRing != q.touchedRing || p.touchedCustomRing != q.touchedCustomRing ||
                p.touchedGravityPortal != q.touchedGravityPortal ||
                p.maybeTouchedBreakableBlock != q.maybeTouchedBreakableBlock ||
                p.touchedPad != q.touchedPad || p.isAccelerating != q.isAccelerating ||
                p.affectedByForces != q.affectedByForces || p.maybeIsBoosted != q.maybeIsBoosted ||
                p.maybeIsFalling != q.maybeIsFalling || p.padRingRelated != q.padRingRelated ||
                p.ringJumpRelated != q.ringJumpRelated || p.maybeIsColliding != q.maybeIsColliding ||
                p.isSliding != q.isSliding || p.isOnIce != q.isOnIce ||
                p.isLocked != q.isLocked || p.controlsDisabled != q.controlsDisabled ||
                p.inputsLocked != q.inputsLocked || p.isDashing != q.isDashing || p.isDead != q.isDead ||
                p.isOutOfBounds != q.isOutOfBounds || p.wasTeleported != q.wasTeleported ||
                p.decreaseBoostSlide != q.decreaseBoostSlide || p.reverseRelated != q.reverseRelated ||
                p.holdingJump != q.holdingJump || p.isHidden != q.isHidden)
                return false;
            if (p.lastFlipTime != q.lastFlipTime || p.lastSpiderFlipTime != q.lastSpiderFlipTime ||
                p.fallStartY != q.fallStartY || p.dashX != q.dashX || p.dashY != q.dashY ||
                p.dashAngle != q.dashAngle || p.dashStartTime != q.dashStartTime ||
                p.dashRing != q.dashRing || p.dashArtTick != q.dashArtTick ||
                p.dashArtSign != q.dashArtSign)
                return false;
            if (p.stateOnGround != q.stateOnGround || p.stateNoAutoJump != q.stateNoAutoJump ||
                p.stateDartSlide != q.stateDartSlide || p.stateHitHead != q.stateHitHead ||
                p.stateFlipGravity != q.stateFlipGravity || p.stateBoostX != q.stateBoostX ||
                p.stateBoostY != q.stateBoostY || p.maybeStateForce2 != q.maybeStateForce2 ||
                p.stateScale != q.stateScale || p.stateForce != q.stateForce ||
                p.stateForceX != q.stateForceX || p.stateForceY != q.stateForceY ||
                p.nForceKeys != q.nForceKeys || p.groundObjectMaterial != q.groundObjectMaterial)
                return false;
            for (int i = 0; i < p.nForceKeys; ++i)
                if (p.forceKeys[i] != q.forceKeys[i]) return false;
            if (p.unk50C != q.unk50C || p.unk510 != q.unk510 || p.collidedObject != q.collidedObject ||
                p.lastGroundObject != q.lastGroundObject || p.preLastGroundObject != q.preLastGroundObject ||
                p.currentSlope != q.currentSlope || p.currentSlope2 != q.currentSlope2 ||
                p.objectSnappedTo != q.objectSnappedTo || p.lastActivatedPortal != q.lastActivatedPortal ||
                p.isRotating != q.isRotating || p.isBallRotating != q.isBallRotating ||
                p.isBallRotating2 != q.isBallRotating2 || p.rotationSpeed != q.rotationSpeed ||
                p.rotateSpeed != q.rotateSpeed || !sameAngle(p, q) ||
                p.rotUncertain != q.rotUncertain || p.rotUnc != q.rotUnc ||
                p.shipRotX != q.shipRotX || p.shipRotY != q.shipRotY)
                return false;
            if (p.touchingRings.size() != q.touchingRings.size() ||
                p.potentialSlopes.size() != q.potentialSlopes.size())
                return false;
            for (size_t i = 0; i < p.touchingRings.size(); ++i)
                if (p.touchingRings[i] != q.touchingRings[i]) return false;
            for (size_t i = 0; i < p.potentialSlopes.size(); ++i)
                if (p.potentialSlopes[i] != q.potentialSlopes[i]) return false;
            return true;
        }

        // returns true if both games will play the rest of the plan the same way
        bool samePhys(Game const& x, Game const& y) {
            if (x.died != y.died || x.completed != y.completed) return false;
            if (!samePlayer(x.p1, y.p1)) return false;
            if (x.isDualMode != y.isDualMode) return false;
            if (x.isDualMode && !samePlayer(x.p2, y.p2)) return false;
            if (x.timeWarp != y.timeWarp || x.cameraZoom != y.cameraZoom ||
                x.targetCameraZoom != y.targetCameraZoom || x.cameraOffsetY != y.cameraOffsetY ||
                x.isFreeMode != y.isFreeMode || x.hasModeGround != y.hasModeGround ||
                x.lastModeHeight != y.lastModeHeight || x.portalCenterY != y.portalCenterY ||
                x.unlinkDualGravity != y.unlinkDualGravity || x.dualTouchTrigger != y.dualTouchTrigger ||
                x.mirrorOn != y.mirrorOn || x.mirrorBack != y.mirrorBack ||
                x.mirrorT != y.mirrorT || x.mirrorDir != y.mirrorDir ||
                x.rng != y.rng || x.tpRng != y.tpRng ||
                x.parkedSpeed != y.parkedSpeed || x.parkedSpeedNoEffects != y.parkedSpeedNoEffects ||
                x.lastMaxPortalY != y.lastMaxPortalY || x.currentChannel != y.currentChannel ||
                x.p1Btn != y.p1Btn || x.p2Btn != y.p2Btn ||
                x.reversedChannels.hash() != y.reversedChannels.hash())
                return false;
            if (x.offsetShift.items.size() != y.offsetShift.items.size()) return false;
            if (x.drawnLarger.items != y.drawnLarger.items || x.enterEffect.items != y.enterEffect.items || x.enterCustom != y.enterCustom) return false;
            for (size_t i = 0; i < x.offsetShift.items.size(); ++i) {
                auto const& a = x.offsetShift.items[i];
                auto const& b = y.offsetShift.items[i];
                if (a.first != b.first || a.second.x != b.second.x || a.second.y != b.second.y) return false;
            }
            if (x.osSize() != y.osSize() || x.triggeredIDs.size() != y.triggeredIDs.size()) return false;
            for (auto const& e : x.objState.items) {
                ObjState const* s = y.osFind(e.first);
                if (!s || e.second.activated != s->activated ||
                    e.second.activatedByPlayer1 != s->activatedByPlayer1 ||
                    e.second.activatedByPlayer2 != s->activatedByPlayer2 ||
                    e.second.destroyed != s->destroyed)
                    return false;
            }
            if (x.objCold && x.objCold != y.objCold) {
                for (auto const& e : x.objCold->items) {
                    if (x.objState.find(e.first)) continue;
                    ObjState const* s = y.osFind(e.first);
                    if (!s || e.second.activated != s->activated ||
                        e.second.activatedByPlayer1 != s->activatedByPlayer1 ||
                        e.second.activatedByPlayer2 != s->activatedByPlayer2 ||
                        e.second.destroyed != s->destroyed)
                        return false;
                }
            }
            for (auto const& id : x.triggeredIDs.items)
                if (!y.triggeredIDs.count(id)) return false;
            if (x.cam.on != y.cam.on) return false;
            if (x.cam.on && cameraHash(x.cam) != cameraHash(y.cam)) return false;
            if (x.trig.on && trigHash(x) != trigHash(y)) return false;
            return true;
        }

        // true if two runs at the same tick will play the same inputs the same way from here on. The cheap fields first:
        // hashing the state costs more than a tick
        bool rejoined(Game& x, Game& y) {
            if (x.p1.y != y.p1.y || x.p2.y != y.p2.y || x.p1.rotation != y.p1.rotation || x.p2.rotation != y.p2.rotation)
                return false;
            trigFillHashes(x);
            trigFillHashes(y);
            return samePhys(x, y);
        }

        // one part of a longer job, as shares of the whole
        struct Stage {
            std::function<void(double)> const* report = nullptr;
            double from = 0.0;
            double to = 1.0;

            void at(int tick, int size) const {
                if (report && *report) (*report)(from + (to - from) * std::clamp(static_cast<double>(tick) / std::max(1, size), 0.0, 1.0));
            }
            Stage part(double a, double b) const { return {report, from + (to - from) * a, from + (to - from) * b}; }
        };

        bool isSet(std::atomic<bool> const* flag) { return flag && flag->load(std::memory_order_relaxed); }

        // plays the plan from tick `from` to `to`, stops on death, level end or cancel
        void run(Game& g, std::vector<uint8_t> const& plan, int from, int to, std::atomic<bool> const* cancel) {
            for (int t = from; t < to && !g.died && !g.completed && !isSet(cancel); ++t)
                stepTick(g, t < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(t)] : 0);
        }

        struct RefFrame {
            float x = 0.f;
            float y = 0.f;
            double vy = 0.0;
            uint8_t mode = 0;
            bool grav = false;
            bool dual = false;
            bool completed = false;
            std::vector<int> activated;
        };

        uint8_t playerModeBits(Player const& p) {
            return static_cast<uint8_t>((p.isShip ? 1 : 0) | (p.isBird ? 2 : 0) | (p.isBall ? 4 : 0) |
                                        (p.isDart ? 8 : 0) | (p.isRobot ? 16 : 0) | (p.isSpider ? 32 : 0) |
                                        (p.isSwing ? 64 : 0));
        }

        bool objActivated(Game const& g, int idx) {
            ObjState const* s = g.osFind(idx);
            if (!s) return false;
            return s->activated || s->activatedByPlayer1 || s->activatedByPlayer2;
        }

        bool matchesObjectives(Game const& g, std::vector<int> const& reqActivated) {
            for (int idx : reqActivated)
                if (!objActivated(g, idx)) return false;
            return true;
        }

        bool nearRef(Game const& g, RefFrame const& rf, float tolX, float tolY, double tolVy) {
            if (g.died) return false;
            if (rf.completed) return g.completed;
            if (g.completed) return false;
            if (g.isDualMode != rf.dual) return false;
            if (playerModeBits(g.p1) != rf.mode || g.p1.isUpsideDown != rf.grav) return false;
            if (std::fabs(g.p1.x - rf.x) > tolX || std::fabs(g.p1.y - rf.y) > tolY) return false;
            if (tolVy >= 0.0 && std::fabs(g.p1.yVelocity - rf.vy) > tolVy) return false;
            return matchesObjectives(g, rf.activated);
        }

        struct RecTail {
            bool ok = false;
            bool spliced = false;
            int startTick = 0;
            int endTick = 0;
            std::vector<uint8_t> inputs;
        };

        // Checks whether `variant` (already shifted at edge `seg`) can survive and recover to the reference
        // corridor/objectives by `targetTick`, first via direct replay, then via a bounded local beam search.
        RecTail findRecovery(Game const& startCur, int firstTouched, int lockEnd, int targetTick,
                             std::vector<uint8_t> const& basePlan, std::vector<uint8_t> const& variant,
                             int segBit, int initLastPress, int minPressGap, int beamWidth,
                             std::vector<Game> const& refStates, std::vector<RefFrame> const& refFrames,
                             std::atomic<bool> const* cancel) {
            RecTail out;
            int const nFrames = static_cast<int>(refFrames.size());
            if (nFrames <= 0 || targetTick <= firstTouched) return out;
            auto frameAt = [&](int t) -> RefFrame const& {
                int const idx = std::clamp(t - firstTouched, 0, nFrames - 1);
                return refFrames[static_cast<size_t>(idx)];
            };
            RefFrame const& endRf = frameAt(targetTick);

            // Step 1: fast direct replay check (no edits after the shifted edge).
            Game g = startCur;
            std::optional<Game> locked;
            bool exactEarly = false;
            int exactTick = targetTick;
            for (int t = firstTouched; t < targetTick && !g.died && !g.completed && !isSet(cancel); ++t) {
                if (t == lockEnd) locked = g;
                stepTick(g, t < static_cast<int>(variant.size()) ? variant[static_cast<size_t>(t)] : 0);
                if (!g.died && t + 1 >= lockEnd && t + 1 - firstTouched < static_cast<int>(refStates.size()) &&
                    samePhys(g, refStates[static_cast<size_t>(t + 1 - firstTouched)])) {
                    exactEarly = true;
                    exactTick = t + 1;
                    break;
                }
            }
            if (exactEarly || (!g.died && (endRf.completed ? g.completed : nearRef(g, endRf, 36.f, 48.f, -1.0)))) {
                out.ok = true;
                out.spliced = false;
                out.endTick = exactTick;
                return out;
            }
            if (cancel && cancel->load()) return out;

            // Step 2: from `lockEnd` (which keeps the shifted press/release edge), run a tiny bounded beam search to
            // recover toward the reference trajectory.
            if (!locked) return out;
            int lastPress = initLastPress;
            for (int t = firstTouched; t < lockEnd; ++t) {
                auto const held = [&](int at) {
                    return at >= 0 && at < static_cast<int>(variant.size()) && ((variant[static_cast<size_t>(at)] >> segBit) & 1u);
                };
                if (held(t) && !held(t - 1)) lastPress = t;
            }

            struct BNode {
                std::unique_ptr<Game> g;
                int parent = -1;
                uint8_t act = 0;
                int lastPress = -1000000;
                int extraPress = 0;
                double score = 0.0;
                int keyY = 0;
                int keyV = 0;
                uint8_t keyHold = 0;
            };
            int const maxBeam = std::clamp(beamWidth, 4, 64);
            int const gapMin = std::max(1, minPressGap);
            uint8_t const bitMask = static_cast<uint8_t>(1u << segBit);
            uint8_t const otherMask = static_cast<uint8_t>(~bitMask & 3u);

            std::vector<std::vector<std::pair<int, uint8_t>>> history;
            history.reserve(static_cast<size_t>(targetTick - lockEnd));
            std::vector<BNode> curBeam;
            BNode root;
            root.g = std::make_unique<Game>(std::move(*locked));
            root.lastPress = lastPress;
            curBeam.push_back(std::move(root));

            // games of dropped nodes, reused to keep their buffers
            std::vector<std::unique_ptr<Game>> spare;
            auto copyOf = [&](Game const& src) {
                if (spare.empty()) return std::make_unique<Game>(src);
                std::unique_ptr<Game> copy = std::move(spare.back());
                spare.pop_back();
                *copy = src;
                return copy;
            };

            int winLayer = -1;
            int winIdx = -1;
            int winTick = targetTick;

            for (int t = lockEnd; t < targetTick; ++t) {
                if (cancel && cancel->load()) return out;
                RefFrame const& rf = frameAt(t + 1);
                uint8_t const baseAct = t < static_cast<int>(basePlan.size()) ? basePlan[static_cast<size_t>(t)] : 0;
                uint8_t const baseBit = baseAct & bitMask;
                uint8_t const otherBits = baseAct & otherMask;
                // a swift stays as it is, on states that hold the same buttons before it
                bool const swift = baseAct > 3;
                uint8_t const baseHeld = t > 0 && t <= static_cast<int>(basePlan.size()) ? basePlan[static_cast<size_t>(t - 1)] & 3 : 0;
                std::vector<BNode> nextBeam;
                nextBeam.reserve(curBeam.size() * 2);

                for (size_t i = 0; i < curBeam.size(); ++i) {
                    BNode& pn = curBeam[i];
                    bool const holding = segBit == 0 ? pn.g->p1Btn : pn.g->p2Btn;
                    if (swift && holding != ((baseHeld & bitMask) != 0)) {
                        spare.push_back(std::move(pn.g));
                        continue;
                    }
                    bool const canPress = holding || (t - pn.lastPress >= gapMin);
                    int const nActs = canPress && !swift ? 2 : 1;
                    for (int k = 0; k < nActs; ++k) {
                        bool const on = swift ? baseBit != 0 : k != 0;
                        uint8_t const act = swift ? baseAct : static_cast<uint8_t>(otherBits | (on ? bitMask : 0u));
                        BNode ch;
                        ch.g = k + 1 < nActs ? copyOf(*pn.g) : std::move(pn.g);
                        stepTick(*ch.g, act);
                        if (ch.g->died) {
                            spare.push_back(std::move(ch.g));
                            continue;
                        }
                        if (t + 1 - firstTouched < static_cast<int>(refStates.size()) &&
                            samePhys(*ch.g, refStates[static_cast<size_t>(t + 1 - firstTouched)])) {
                            history.push_back({});
                            auto& stepHist = history.back();
                            stepHist.resize(nextBeam.size() + 1);
                            for (size_t h = 0; h < nextBeam.size(); ++h)
                                stepHist[h] = {nextBeam[h].parent, nextBeam[h].act};
                            stepHist.back() = {static_cast<int>(i), act};
                            winLayer = static_cast<int>(history.size()) - 1;
                            winIdx = static_cast<int>(nextBeam.size());
                            winTick = t + 1;
                            break;
                        }
                        if (ch.g->completed) {
                            if (endRf.completed) {
                                history.push_back({});
                                auto& stepHist = history.back();
                                stepHist.resize(nextBeam.size() + 1);
                                for (size_t h = 0; h < nextBeam.size(); ++h)
                                    stepHist[h] = {nextBeam[h].parent, nextBeam[h].act};
                                stepHist.back() = {static_cast<int>(i), act};
                                winLayer = static_cast<int>(history.size()) - 1;
                                winIdx = static_cast<int>(nextBeam.size());
                                winTick = t + 1;
                                break;
                            }
                            continue;
                        }
                        double pen = 0.0;
                        if (playerModeBits(ch.g->p1) != rf.mode || ch.g->p1.isUpsideDown != rf.grav ||
                            ch.g->isDualMode != rf.dual)
                            pen += 5000.0;
                        double const dx = std::fabs(ch.g->p1.x - rf.x);
                        double const dy = std::fabs(ch.g->p1.y - rf.y);
                        double const dv = std::fabs(ch.g->p1.yVelocity - rf.vy);
                        if (dy > 240.0) continue;
                        int missObj = 0;
                        for (int idx : rf.activated)
                            if (!objActivated(*ch.g, idx)) ++missObj;
                        bool const isPress = (on && !holding) || swift;
                        ch.lastPress = isPress ? t : pn.lastPress;
                        ch.extraPress = pn.extraPress + (isPress ? 1 : 0);
                        ch.parent = static_cast<int>(i);
                        ch.act = act;
                        ch.score = dx * 0.5 + dy * 1.2 + dv * 12.0 + pen + missObj * 1000.0 +
                                   ((act & bitMask) != baseBit ? 2.5 : 0.0) +
                                   ch.extraPress * 4.0 +
                                   (ch.g->hazGap < 6.f ? (6.0 - ch.g->hazGap) * 3.0 : 0.0);
                        ch.keyY = static_cast<int>(std::floor(ch.g->p1.y / 2.f));
                        ch.keyV = static_cast<int>(std::floor(ch.g->p1.yVelocity / 0.5));
                        ch.keyHold = static_cast<uint8_t>(on);
                        nextBeam.push_back(std::move(ch));
                    }
                    if (winLayer >= 0) break;
                }
                if (winLayer >= 0) break;
                if (nextBeam.empty()) return out;

                std::sort(nextBeam.begin(), nextBeam.end(),
                          [](BNode const& a, BNode const& b) { return a.score < b.score; });
                std::vector<BNode> pruned;
                pruned.reserve(static_cast<size_t>(maxBeam));
                for (auto& cand : nextBeam) {
                    bool dup = false;
                    for (auto const& kept : pruned) {
                        if (kept.keyY == cand.keyY && kept.keyV == cand.keyV && kept.keyHold == cand.keyHold &&
                            playerModeBits(kept.g->p1) == playerModeBits(cand.g->p1) &&
                            kept.g->p1.isUpsideDown == cand.g->p1.isUpsideDown) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup) continue;
                    pruned.push_back(std::move(cand));
                    if (static_cast<int>(pruned.size()) >= maxBeam) break;
                }
                for (auto& cand : nextBeam)
                    if (cand.g) spare.push_back(std::move(cand.g));
                std::vector<std::pair<int, uint8_t>> stepHist;
                stepHist.reserve(pruned.size());
                for (auto const& n : pruned) stepHist.emplace_back(n.parent, n.act);
                history.push_back(std::move(stepHist));
                curBeam = std::move(pruned);
            }

            if (winLayer < 0) {
                for (size_t i = 0; i < curBeam.size(); ++i) {
                    if (nearRef(*curBeam[i].g, endRf, 36.f, 48.f, 4.5)) {
                        winLayer = static_cast<int>(history.size()) - 1;
                        winIdx = static_cast<int>(i);
                        winTick = targetTick;
                        break;
                    }
                }
            }
            if (winLayer < 0) return out;

            std::vector<uint8_t> tail(static_cast<size_t>(winLayer + 1), 0);
            int idx = winIdx;
            for (int l = winLayer; l >= 0; --l) {
                auto const& e = history[static_cast<size_t>(l)][static_cast<size_t>(idx)];
                tail[static_cast<size_t>(l)] = e.second;
                idx = e.first;
            }
            bool differs = false;
            for (size_t k = 0; k < tail.size(); ++k) {
                int const t = lockEnd + static_cast<int>(k);
                uint8_t const orig = t < static_cast<int>(variant.size()) ? variant[static_cast<size_t>(t)] : 0;
                if (tail[k] != orig) {
                    differs = true;
                    break;
                }
            }
            out.ok = true;
            out.spliced = differs;
            out.startTick = lockEnd;
            out.endTick = winTick;
            if (differs) out.inputs = std::move(tail);
            return out;
        }

        std::vector<Seg> extractSegs(std::vector<uint8_t> const& plan) {
            int const planSize = static_cast<int>(plan.size());
            std::vector<Seg> segs;
            for (int bit = 0; bit < 2; ++bit) {
                int segStart = -1;
                for (int t = 0; t <= planSize; ++t) {
                    bool const on = t < planSize && ((plan[static_cast<size_t>(t)] >> bit) & 1u);
                    if (on && segStart < 0) segStart = t;
                    if (!on && segStart >= 0) {
                        segs.push_back(Seg{bit, segStart, t});
                        segStart = -1;
                    }
                }
            }
            std::sort(segs.begin(), segs.end(), [](Seg const& x, Seg const& y) { return x.a != y.a ? x.a < y.a : x.bit < y.bit; });
            return segs;
        }

        struct Edge {
            int pos;
            int seg;
            bool press;
        };

        // how far robustifyPlan has walked through the edges
        struct Walk {
            std::vector<uint8_t> plan;
            std::vector<Seg> segs;
            std::vector<Edge> edges;
            std::vector<int> pressWindow;
            Game cur;
            int curTick = 0;
            int skipUntil = 0;
            size_t ei = 0;
            RobustReport rep;
        };

        // plays a changed plan to its end, to know if the change can stay
        struct TailCheck {
            enum class State { Pending, Passed, Failed };

            Game g;
            std::vector<uint8_t> plan;
            std::optional<Game> old;  // plays the plan before the change, which passes
            bool matchEnd = false;    // the plan does not complete: its end state has to stay
            int last = 0;             // the plans are the same from this tick on
            int from = 0;
            int tick = 0;
            Walk before;
            State state = State::Pending;
            bool busy = false;
            std::atomic<bool> dropped{false};

            // plays until the verdict is known, stays Pending if stopped before
            State play(std::atomic<bool> const& pause, std::atomic<bool> const* cancel) {
                int const size = static_cast<int>(plan.size());
                // a change the run has not forgotten after this long mostly stays, then the old plan is not worth playing
                int const settle = static_cast<int>((g.world && g.world->tps > 0.0 ? g.world->tps : 240.0) * 3.0);
                while (tick < size && !g.died && (matchEnd || !g.completed)) {
                    if (isSet(&pause) || isSet(cancel) || isSet(&dropped)) {
                        // another thread may go on, while the memos of this one still hold parts of the state
                        trigFillHashes(g);
                        if (old) trigFillHashes(*old);
                        return State::Pending;
                    }
                    run(g, plan, tick, tick + 1, nullptr);
                    if (old) run(*old, before.plan, tick, tick + 1, nullptr);
                    ++tick;
                    if (!old) continue;
                    if (tick >= last && !g.died && !g.completed && !old->died && !old->completed && rejoined(g, *old))
                        return State::Passed;
                    if (!matchEnd && (tick >= last + settle || old->died || old->completed)) old.reset();
                }
                bool const ok = !g.died && (matchEnd ? old && !old->died && samePhys(*old, g) : g.completed);
                return ok ? State::Passed : State::Failed;
            }
        };

        // The threads of robustifyPlan. The probes of the current edge come first, the main thread waits for them. In the
        // time left they run the tail checks: the walk goes on as if a changed plan was fine and comes back if it was not,
        // so the result is the same as when each check is awaited.
        class Crew {
        public:
            Crew(int threads, std::function<void()> const& init, std::atomic<bool> const* cancel) : m_cancel(cancel) {
                for (int i = 1; i < threads; ++i) {
                    try {
                        m_workers.emplace_back([this, init] { loop(init); });
                    } catch (std::system_error const&) {
                        break;
                    }
                }
            }

            ~Crew() {
                {
                    std::lock_guard<std::mutex> lock(m_mx);
                    m_quit = true;
                    m_pause = true;
                }
                m_wake.notify_all();
                for (auto& t : m_workers) t.join();
            }

            // runs job(0) to job(count - 1) on all the threads, started in that order
            void probe(int count, std::function<void(int)> const& job) {
                std::unique_lock<std::mutex> lock(m_mx);
                m_job = &job;
                m_next = 0;
                m_count = count;
                m_pause = count > 0;
                m_wake.notify_all();
                while (m_next < m_count) runProbe(lock);
                m_done.wait(lock, [this] { return m_active == 0; });
                m_job = nullptr;
                rethrow();
            }

            void check(std::shared_ptr<TailCheck> tail) {
                {
                    std::lock_guard<std::mutex> lock(m_mx);
                    m_tails.push_back(std::move(tail));
                }
                m_wake.notify_one();
            }

            // Takes the walk back to before the first change that failed, returns false if there is none. Waits for every
            // check if `all`, else only when too many are left.
            bool rollBack(Walk& walk, bool all) {
                size_t const most = all ? 0 : m_workers.size() * 4;
                std::unique_lock<std::mutex> lock(m_mx);
                while (true) {
                    rethrow();
                    if (isSet(m_cancel)) return false;
                    std::erase_if(m_tails, [](auto const& t) { return t->state == TailCheck::State::Passed; });
                    auto const failed = std::find_if(m_tails.begin(), m_tails.end(),
                                                     [](auto const& t) { return t->state == TailCheck::State::Failed; });
                    if (failed != m_tails.end()) {
                        walk = std::move((*failed)->before);
                        for (auto it = failed; it != m_tails.end(); ++it) (*it)->dropped = true;
                        m_tails.erase(failed, m_tails.end());
                        return true;
                    }
                    if (m_tails.size() <= most) return false;
                    if (auto const tail = nextTail())
                        runTail(lock, tail);
                    else if (!isSet(m_cancel))
                        m_done.wait(lock);
                }
            }

        private:
            std::atomic<bool> const* m_cancel;
            std::vector<Thread> m_workers;
            std::mutex m_mx;
            std::condition_variable m_wake;
            std::condition_variable m_done;
            std::function<void(int)> const* m_job = nullptr;
            int m_next = 0;
            int m_count = 0;
            int m_active = 0;
            std::deque<std::shared_ptr<TailCheck>> m_tails;
            std::atomic<bool> m_pause{false};  // tail checks give their thread back
            bool m_quit = false;
            std::exception_ptr m_error;

            void rethrow() {
                if (m_error) std::rethrow_exception(std::exchange(m_error, nullptr));
            }

            // the free check that played the least: a bad change mostly dies early
            std::shared_ptr<TailCheck> nextTail() const {
                std::shared_ptr<TailCheck> best;
                if (m_error || isSet(m_cancel)) return best;
                for (auto const& t : m_tails)
                    if (!t->busy && t->state == TailCheck::State::Pending && (!best || t->tick - t->from < best->tick - best->from))
                        best = t;
                return best;
            }

            // runs f without the lock, keeps its exception for the main thread
            template <class F>
            void unlocked(std::unique_lock<std::mutex>& lock, F&& f) {
                std::exception_ptr error;
                lock.unlock();
                try {
                    f();
                } catch (...) {
                    error = std::current_exception();
                }
                lock.lock();
                if (error && !m_error) m_error = error;
            }

            void runProbe(std::unique_lock<std::mutex>& lock) {
                int const k = m_next++;
                if (m_next == m_count) m_pause = false;
                ++m_active;
                unlocked(lock, [&] { (*m_job)(k); });
                if (--m_active == 0) m_done.notify_one();
            }

            void runTail(std::unique_lock<std::mutex>& lock, std::shared_ptr<TailCheck> const& tail) {
                auto state = TailCheck::State::Pending;
                tail->busy = true;
                unlocked(lock, [&] { state = tail->play(m_pause, m_cancel); });
                tail->busy = false;
                tail->state = state;
                m_done.notify_one();
            }

            void loop(std::function<void()> const& init) {
                if (init) init();
                std::unique_lock<std::mutex> lock(m_mx);
                while (!m_quit) {
                    if (m_next < m_count)
                        runProbe(lock);
                    else if (auto const tail = nextTail())
                        runTail(lock, tail);
                    else
                        m_wake.wait(lock);
                }
            }
        };
    }

    // tries every shift of each edge, keeps the ones that end in the same state (or recover safely when opt.recoverySafe), then centers the edge
    namespace {
        // portals a state has taken so far, counted while each is still fresh in the state
        struct PortalTally {
            size_t next = 0;
            int taken = 0;

            void note(Game const& g) {
                if (!g.world) return;
                auto const& order = g.world->clusterPassX;
                for (; next < order.size() && order[next].first <= g.p1.x; ++next)
                    for (int m : g.world->portalClusters[static_cast<size_t>(order[next].second)].members)
                        if (objActivated(g, m)) {
                            ++taken;
                            break;
                        }
            }
        };

        // plays the plan from `from` to its end; true if it completes, or ends exactly in the `rejoin` state
        bool finishes(Game g, PortalTally tally, std::vector<uint8_t> const& plan, int from, int& portals,
                      std::atomic<bool> const* cancel, Game const* rejoin) {
            for (int t = from; t < static_cast<int>(plan.size()) && !g.died && !g.completed; ++t) {
                if (isSet(cancel)) return false;
                stepTick(g, plan[static_cast<size_t>(t)]);
                tally.note(g);
            }
            portals = tally.taken;
            if (!rejoin) return g.completed && !g.died;
            trigFillHashes(g);
            return !g.died && samePhys(g, *rejoin);
        }

        // like finishes for a change of the plan `old`, which finishes: settled as soon as both play the same again
        bool finishesLike(Game const& cur, PortalTally const& tally, std::vector<uint8_t> const& plan, std::vector<uint8_t> const& old,
                          int from, int wanted, int& portals, std::atomic<bool> const* cancel, Game const* rejoin) {
            int const size = static_cast<int>(plan.size());
            int const last = static_cast<int>(std::mismatch(plan.rbegin(), plan.rend(), old.rbegin()).first.base() - plan.begin());
            double const tps = cur.world && cur.world->tps > 0.0 ? cur.world->tps : 240.0;
            int const end = std::min(size, last + static_cast<int>(tps * 3.0));
            Game x = cur;
            Game y = cur;
            for (int t = from; t < end && !isSet(cancel); ++t) {
                stepTick(x, plan[static_cast<size_t>(t)]);
                stepTick(y, old[static_cast<size_t>(t)]);
                if (x.died) return false;
                if (y.died || x.completed || y.completed) break;
                if (t + 1 < last || !rejoined(x, y)) continue;
                portals = wanted;
                return true;
            }
            return finishes(cur, tally, plan, from, portals, cancel, rejoin);
        }

        // true if both games become exactly the same within `ticks` ticks of the plan from `from` on: the drawn angle of a
        // wave, for one, takes some ticks to forget another way in
        bool meets(Game x, Game y, std::vector<uint8_t> const& plan, int from, int ticks, bool* angleOnly = nullptr) {
            if (angleOnly) *angleOnly = false;
            double const tps = x.world && x.world->tps > 0.0 ? x.world->tps : 240.0;
            int const size = static_cast<int>(plan.size());
            int end = std::min(size, from + ticks);
            int const longest = std::min(size, from + std::max(ticks, static_cast<int>(tps * 3.0)));
            for (int t = from;; ++t) {
                if (x.died || y.died || x.completed != y.completed) return false;
                if (x.p1.y != y.p1.y || x.p2.y != y.p2.y) return false;
                if (x.completed) return true;
                if (sameAngle(x.p1, y.p1) && sameAngle(x.p2, y.p2)) {
                    trigFillHashes(x);
                    trigFillHashes(y);
                    if (samePhys(x, y)) return true;
                }
                if (t >= end) {
                    // the angle of a wave takes longer
                    if (end >= longest || (!x.p1.isDart && !(x.isDualMode && x.p2.isDart))) {
                        if (angleOnly && end >= longest && x.p1.y == y.p1.y && x.p2.y == y.p2.y &&
                            (!sameAngle(x.p1, y.p1) || !sameAngle(x.p2, y.p2)))
                            *angleOnly = true;
                        return false;
                    }
                    end = longest;
                }
                stepTick(x, plan[static_cast<size_t>(t)]);
                stepTick(y, plan[static_cast<size_t>(t)]);
            }
        }

        // Takes short runs of a button out by moving the turns around them: the blip [e1, e2) goes away and its length is
        // shared between the edge before (e0) and the edge after (e3). Only the ticks around it are played, and a change
        // stays only if the state after them is exactly the old one, so the rest of the plan plays as before. A wave ends
        // up at the same height for every share, up to rounding, and one of the shares usually lands on it exactly.
        int absorbBlips(Game const& start, std::vector<uint8_t>& plan, int first, int shortTicks, int maxWindow,
                        std::atomic<bool> const* cancel, std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> deadline, Stage const& stage, bool wavesOnly = false) {
            int const size = static_cast<int>(plan.size());
            int removed = 0;
            auto late = [&] { return isSet(cancel) || std::chrono::steady_clock::now() > deadline; };
            for (int bit = 0; bit < 2; ++bit) {
                uint8_t const mask = static_cast<uint8_t>(1u << bit);
                std::vector<int> edges;
                for (int t = std::max(1, first); t < size; ++t)
                    if ((plan[static_cast<size_t>(t)] ^ plan[static_cast<size_t>(t - 1)]) & mask) edges.push_back(t);
                Game cur = start;
                int curTick = 0;
                std::vector<uint8_t> window;
                for (size_t k = 1; k + 2 < edges.size() && !late();) {
                    int const e0 = edges[k - 1];
                    int const e1 = edges[k];
                    int const e2 = edges[k + 1];
                    int const e3 = edges[k + 2];
                    int const len = e2 - e1;
                    int const before = k >= 2 ? edges[k - 2] : first;
                    int const after = k + 3 < edges.size() ? edges[k + 3] : size;
                    int const from = std::max({curTick, first, e0 - len});
                    int const end = e3 + len + 1;
                    if (from > e0 || len > shortTicks || end > size || end - from > maxWindow) {
                        ++k;
                        continue;
                    }
                    stage.part(bit * 0.5, bit * 0.5 + 0.5).at(from, size);
                    for (; curTick < from && !cur.died && !cur.completed; ++curTick) stepTick(cur, plan[static_cast<size_t>(curTick)]);
                    if (cur.died || cur.completed) break;
                    if (wavesOnly && !(bit == 1 && cur.isDualMode ? cur.p2 : cur.p1).isDart) {
                        ++k;
                        continue;
                    }
                    Game ref = cur;
                    for (int t = from; t < end && !ref.died && !ref.completed; ++t) stepTick(ref, plan[static_cast<size_t>(t)]);
                    if (ref.died || ref.completed) break;
                    bool const on = (plan[static_cast<size_t>(e1)] & mask) != 0;
                    bool done = false;
                    int const step = std::max(1, len / 12);
                    // signs of the two moves: later / earlier in plain flight, the others across a gravity change
                    for (auto const [s0, s3] : {std::pair{1, -1}, {-1, 1}, {1, 1}, {-1, -1}}) {
                        for (int share = 0; share <= len && !done && !late(); share += step) {
                            int const n0 = e0 + s0 * share;
                            int const n3 = e3 + s3 * (len - share);
                            if (n0 < from || n3 <= n0 || n3 >= end) continue;
                            // with nothing or everything on one side, the equal signs repeat an earlier pair
                            if (s0 == s3 && (share == 0 || share == len)) continue;
                            if ((s0 < 0 && share > 0 && n0 - before <= len) || (s3 > 0 && share < len && after - n3 <= len)) continue;
                            window.assign(plan.begin() + from, plan.begin() + end);
                            for (int t = std::min(e0, n0); t < std::max(e3, n3); ++t) {
                                uint8_t& b = window[static_cast<size_t>(t - from)];
                                bool const held = (t >= n0 && t < n3) ? !on : on;
                                b = static_cast<uint8_t>(held ? (b | mask) : (b & ~mask));
                            }
                            bool swifts = false;
                            for (int t = from; t < end && !swifts; ++t)
                                swifts = swiftOf(plan[static_cast<size_t>(t)]) &&
                                         window[static_cast<size_t>(t - from)] != plan[static_cast<size_t>(t)];
                            if (swifts) continue;
                            Game g = cur;
                            for (uint8_t b : window) {
                                stepTick(g, b);
                                if (g.died || g.completed) break;
                            }
                            if (g.died || g.completed || g.p1.y != ref.p1.y || g.p2.y != ref.p2.y) continue;
                            if (!meets(g, ref, plan, end, shortTicks * 6)) continue;
                            std::copy(window.begin(), window.end(), plan.begin() + from);
                            edges[k - 1] = n0;
                            edges[k + 2] = n3;
                            edges.erase(edges.begin() + static_cast<long>(k), edges.begin() + static_cast<long>(k) + 2);
                            ++removed;
                            done = true;
                        }
                        if (done || late()) break;
                    }
                    // the run before the merged one may be the next to go
                    if (!done) ++k;
                    else if (k > 1) --k;
                }
            }
            return removed;
        }

        // Smooths a stretch flown as a wave: finds, tick by tick, the inputs with the fewest and longest runs of one
        // button that reach exactly the state of the plan at the end of the stretch. The other button stays as it is.
        struct WaveSmoother {
            struct Node {
                Game g;
                int parent;
                int edge;     // tick of the last change of the button
                float cost;   // edges and short runs so far
                bool on;
                bool flipped = false;  // gravity changed on the last tick: the button may change with it
            };
            struct Step {
                int parent;
                bool on;
            };

            uint8_t mask = 1;
            double tps = 240.0;
            int shortTicks = 36;
            size_t maxNodes = 1200;

            // what a run of `len` ticks costs: 1 for its edge, up to 7 more when it is short
            float runCost(int len) const {
                float const x = std::min(1.f, static_cast<float>(len) / static_cast<float>(shortTicks));
                return 1.f + 7.f * (1.f - x) * (1.f - x);
            }

            Player const& flyer(Game const& g) const { return mask == 2 ? g.p2 : g.p1; }

            bool flying(Game const& g) const {
                if (g.isPlatformer || g.p1.isSideways) return false;
                if (mask == 2) return g.isDualMode && g.p2.isDart;
                return g.p1.isDart && (g.twoPlayerMode || !g.isDualMode || g.p2.isDart);
            }

            float planCost(std::vector<uint8_t> const& plan, int from, int end, int edge, int endEdge) const {
                float cost = 0;
                bool on = plan[static_cast<size_t>(from - 1)] & mask;
                for (int t = from; t < end; ++t) {
                    bool const now = plan[static_cast<size_t>(t)] & mask;
                    if (now == on) continue;
                    cost += runCost(t - edge);
                    edge = t;
                    on = now;
                }
                return cost + runCost(endEdge - edge);
            }

            // state before tick `from`, the plan between `from` and `end`; true if it found a smoother way
            bool smooth(Game const& start, Game const& target, std::vector<uint8_t>& plan, int from, int end, int edge,
                        int endEdge, float maxStep, int stride, std::atomic<bool> const* cancel,
                        std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> deadline) const {
                float const old = planCost(plan, from, end, edge, endEdge);
                auto held = [&](int t) { return (plan[static_cast<size_t>(t)] & mask) != 0; };
                std::vector<Node> cur, next;
                std::vector<std::vector<Step>> steps;
                cur.push_back({start, -1, edge, 0.f, (plan[static_cast<size_t>(from - 1)] & mask) != 0});
                std::unordered_map<uint64_t, int> seen;
                float const goalY = flyer(target).y;
                for (int t = from; t < end; ++t) {
                    if (isSet(cancel) || std::chrono::steady_clock::now() > deadline) return false;
                    next.clear();
                    seen.clear();
                    bool const turn = (t - from) % stride == 0 || held(t) != held(t - 1);
                    float const reach = maxStep * static_cast<float>(end - t - 1) + 0.5f;
                    uint8_t const base = static_cast<uint8_t>(plan[static_cast<size_t>(t)] & ~mask);
                    for (size_t i = 0; i < cur.size(); ++i) {
                        Node& n = cur[i];
                        bool const mayTurn = turn || n.flipped;
                        bool const wasDown = flyer(n.g).isUpsideDown;
                        for (int flip = 0; flip <= (mayTurn ? 1 : 0); ++flip) {
                            bool const on = n.on != (flip != 0);
                            float const cost = n.cost + (flip ? runCost(t - n.edge) : 0.f);
                            // the run still open costs at least what it would if it went on to the end
                            int const age = flip ? t : n.edge;
                            if (cost + runCost(endEdge - age) >= old - 0.5f) continue;
                            Node child{flip || !mayTurn ? std::move(n.g) : n.g, static_cast<int>(i), age, cost, on};
                            stepTick(child.g, static_cast<uint8_t>(on ? (base | mask) : base));
                            if (child.g.died || child.g.completed || !flying(child.g)) continue;
                            float const y = flyer(child.g).y;
                            if (std::fabs(y - goalY) > reach) continue;
                            Player const& p = flyer(child.g);
                            child.flipped = p.isUpsideDown != wasDown;
                            uint64_t const key = (static_cast<uint64_t>(std::llround(static_cast<double>(y) * 256.0)) << 4) ^
                                                 (on ? 1u : 0u) ^ (p.isUpsideDown ? 2u : 0u) ^ (p.vehicleSize < 1.f ? 4u : 0u);
                            float const worth = cost + runCost(t + 1 - age);
                            auto const [it, fresh] = seen.try_emplace(key, static_cast<int>(next.size()));
                            if (fresh) {
                                next.push_back(std::move(child));
                                continue;
                            }
                            Node& other = next[static_cast<size_t>(it->second)];
                            if (worth < other.cost + runCost(t + 1 - other.edge)) other = std::move(child);
                        }
                    }
                    if (next.empty() || next.size() > maxNodes) return false;
                    auto& layer = steps.emplace_back();
                    layer.reserve(next.size());
                    for (Node const& n : next) layer.push_back({n.parent, n.on});
                    cur.swap(next);
                }
                int best = -1;
                float bestCost = old - 0.5f;
                bool const endOn = (plan[static_cast<size_t>(end - 1)] & mask) != 0;
                for (size_t i = 0; i < cur.size(); ++i) {
                    Node& n = cur[i];
                    float const cost = n.cost + runCost(endEdge - n.edge);
                    if (n.on != endOn || cost >= bestCost || n.g.p1.y != target.p1.y || n.g.p2.y != target.p2.y) continue;
                    if (!meets(n.g, target, plan, end, shortTicks * 6)) continue;
                    best = static_cast<int>(i);
                    bestCost = cost;
                }
                if (best < 0) return false;
                for (int t = end - 1; t >= from; --t) {
                    Step const s = steps[static_cast<size_t>(t - from)][static_cast<size_t>(best)];
                    uint8_t& b = plan[static_cast<size_t>(t)];
                    b = static_cast<uint8_t>(s.on ? (b | mask) : (b & ~mask));
                    best = s.parent;
                }
                return true;
            }
        };

        // smooths the wave stretches of `plan` around their short runs, from index `first` on
        int smoothWaves(Game const& start, std::vector<uint8_t>& plan, int first, double tps, int shortTicks,
                        std::atomic<bool> const* cancel,
                        std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> deadline, Stage const& stage) {
            int const size = static_cast<int>(plan.size());
            int const half = std::max(8, static_cast<int>(tps * 0.3));
            int const stride = std::max(1, static_cast<int>(std::lround(tps / 240.0)));
            int changed = 0;
            for (int bit = 0; bit < (start.twoPlayerMode ? 2 : 1); ++bit) {
                WaveSmoother w;
                w.mask = static_cast<uint8_t>(1u << bit);
                w.tps = tps;
                w.shortTicks = shortTicks;
                auto held = [&](int t) { return (plan[static_cast<size_t>(t)] & w.mask) != 0; };
                Game cur = start;
                int curTick = 0;
                int done = std::max(1, first);  // everything before is settled
                while (!isSet(cancel) && std::chrono::steady_clock::now() < deadline) {
                    // next short run
                    int a = done;
                    int b = size;
                    for (; a < size; a = b) {
                        while (a < size && held(a) == held(a - 1)) ++a;
                        for (b = a + 1; b < size && held(b) == held(b - 1);) ++b;
                        if (b >= size || b - a <= shortTicks / 2) break;
                    }
                    if (a >= size || b >= size) break;
                    done = b;
                    stage.at(a, size);
                    int from = std::max({curTick, first, 1, a - half / 2});
                    for (; curTick < from && !cur.died && !cur.completed; ++curTick) stepTick(cur, plan[static_cast<size_t>(curTick)]);
                    if (cur.died || cur.completed) break;
                    // the part around the run where the plan flies as a wave, without swifts
                    Game g = cur;
                    int waveFrom = w.flying(g) ? from : -1;
                    int end = -1;
                    Game startOf = cur;
                    Game target = cur;
                    float maxStep = 0;
                    for (int t = from; t < std::min(size, a + half * 2); ++t) {
                        float const y = w.flyer(g).y;
                        stepTick(g, plan[static_cast<size_t>(t)]);
                        bool const ok = !g.died && !g.completed && w.flying(g) && !swiftOf(plan[static_cast<size_t>(t)]);
                        if (!ok) {
                            if (t >= a) break;
                            waveFrom = -1;
                            if (g.died || g.completed) break;
                            continue;
                        }
                        if (waveFrom < 0) {
                            waveFrom = t + 1;
                            startOf = g;
                            maxStep = 0;
                            continue;
                        }
                        maxStep = std::max(maxStep, std::fabs(w.flyer(g).y - y));
                        if (t + 1 > b) {
                            end = t + 1;
                            target = g;
                        }
                    }
                    if (waveFrom < 0 || waveFrom >= a || end < 0) continue;
                    int edge = waveFrom - 1;
                    while (edge > 0 && held(edge) == held(edge - 1)) --edge;
                    int endEdge = end;
                    while (endEdge < size && held(endEdge) == held(end - 1)) ++endEdge;
                    if (w.smooth(startOf, target, plan, waveFrom, end, edge, endEdge, maxStep * 1.01f, stride, cancel, deadline))
                        ++changed;
                    done = std::max(b, std::min(end, a + half * 5 / 4));
                }
            }
            return changed;
        }

        // Centers the lines of a wave. The path is a row of straight lines; moving the press and the release of one line
        // together slides that line alone, what follows stays as it is. Each line goes to the middle of the way it can
        // slide. A line stays where it is unless the state after it is exactly the old one. Returns the lines moved.
        int centerLines(Game const& start, std::vector<uint8_t>& plan, int first, double tps, int minGap,
                        std::atomic<bool> const* cancel,
                        std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> deadline, Stage const& stage) {
            int const size = static_cast<int>(plan.size());
            int const stride = std::max(1, static_cast<int>(std::lround(tps / 240.0)));
            int const reach = std::max(8, static_cast<int>(std::lround(tps * 0.25)));
            int const settle = std::max(8, static_cast<int>(std::lround(tps * 0.9)));
            int moved = 0;
            auto late = [&] { return isSet(cancel) || std::chrono::steady_clock::now() > deadline; };
            for (int bit = 0; bit < (start.twoPlayerMode ? 2 : 1); ++bit) {
                WaveSmoother w;
                w.mask = static_cast<uint8_t>(1u << bit);
                // A line that stayed is tried again only after a move near it. `moves` holds the ticks where each move
                // changed the inputs or the state, `tried` how many there were when each line was last tried
                std::vector<std::pair<int, int>> moves;
                std::vector<int> tried;
                int const forgotten = std::max(settle, static_cast<int>(tps * 3.0)) + 1;  // as far as meets looks
                for (int sweep = 0; sweep < 5 && !late(); ++sweep) {
                    int const movedBefore = moved;
                    std::vector<int> edges;
                    for (int t = std::max(1, first); t < size; ++t)
                        if ((plan[static_cast<size_t>(t)] ^ plan[static_cast<size_t>(t - 1)]) & w.mask) edges.push_back(t);
                    Game cur = start;
                    int curTick = 0;
                    for (size_t k = 0; k + 1 < edges.size() && !late(); ++k) {
                        stage.part(sweep / 5.0, (sweep + 1) / 5.0).at(edges[k], size);
                        int const a = edges[k];
                        int const b = edges[k + 1];
                        int const before = k ? edges[k - 1] : first;
                        int const after = k + 2 < edges.size() ? edges[k + 2] : size;
                        int const prevLen = a - before;
                        int const nextLen = after - b;
                        int const keepFloor = std::max(1, static_cast<int>(std::lround(tps * 0.03)));
                        // tight-corridor legs can still slide without erasing their neighbors
                        int const keepPrev = std::max(1, std::min(prevLen / 2, keepFloor));
                        int const keepNext = std::max(1, std::min(nextLen / 2, keepFloor));
                        int lo = std::max({-reach, before - a + keepPrev, curTick - a, 1 - a});
                        int hi = std::min({reach, after - b - keepNext, size - b - 2});
                        if (hi - lo < 1 || lo > 0 || hi < 0) continue;
                        tried.resize(edges.size(), -1);
                        if (tried[k] >= 0 && std::none_of(moves.begin() + tried[k], moves.end(), [&](std::pair<int, int> const& m) {
                                return m.first <= b + reach + forgotten && m.second >= a - reach;
                            }))
                            continue;
                        tried[k] = static_cast<int>(moves.size());
                        for (; curTick < a + lo && !cur.died && !cur.completed; ++curTick) stepTick(cur, plan[static_cast<size_t>(curTick)]);
                        if (cur.died || cur.completed) break;
                        // if a + lo sits before a wave portal, advance lo to where wave flight starts
                        while (lo < 0 && !w.flying(cur) && !cur.died && !cur.completed) {
                            stepTick(cur, plan[static_cast<size_t>(curTick)]);
                            ++curTick;
                            ++lo;
                        }
                        if (cur.died || cur.completed || !w.flying(cur) || hi - lo < 1) continue;
                        bool const on = (plan[static_cast<size_t>(a)] & w.mask) != 0;
                        auto play = [&](Game& g, int t, bool hold) {
                            uint8_t const v = plan[static_cast<size_t>(t)];
                            stepTick(g, static_cast<uint8_t>(hold ? (v | w.mask) : (v & ~w.mask)));
                            return !g.died && !g.completed && w.flying(g);
                        };
                        // the plan after the line, at every tick a moved line may end; shrink hi if a mode portal ends wave flight
                        std::vector<Game> ref;
                        {
                            Game g = cur;
                            bool ok = true;
                            for (int t = a + lo; t <= b + hi; ++t) {
                                if (!play(g, t, (plan[static_cast<size_t>(t)] & w.mask) != 0)) {
                                    if (t > b) {
                                        hi = t - 1 - b;
                                        break;
                                    }
                                    ok = false;
                                    break;
                                }
                                if (t >= b) ref.push_back(g);
                            }
                            if (!ok || hi < 0 || hi - lo < 1) continue;
                        }
                        bool const clean = std::none_of(plan.begin() + a + lo, plan.begin() + b + hi + 1, [](uint8_t v) { return swiftOf(v) != 0; });
                        if (!clean) continue;
                        // the line before, going on to where the moved line starts
                        std::vector<std::optional<Game>> at(static_cast<size_t>(hi - lo + 1));
                        {
                            Game g = cur;
                            for (int d = lo; d <= hi; ++d) {
                                at[static_cast<size_t>(d - lo)] = g;
                                if (d < hi && !play(g, a + d, !on)) break;
                            }
                        }
                        auto slide = [&](int d) -> std::optional<Game> {
                            std::optional<Game> g = at[static_cast<size_t>(d - lo)];
                            if (!g) return g;
                            for (int t = a + d; t <= b + std::max(d, 0); ++t)
                                if (!play(*g, t, t < b + d ? on : !on)) return std::nullopt;
                            Game const& r = ref[static_cast<size_t>(std::max(d, 0))];
                            if (std::fabs(g->p1.y - r.p1.y) > 0.1f || std::fabs(g->p2.y - r.p2.y) > 0.1f) return std::nullopt;
                            return g;
                        };
                        int from = 0;
                        int to = 0;
                        while (from - stride >= lo && slide(from - stride)) from -= stride;
                        while (from - 1 >= lo && slide(from - 1)) --from;
                        while (to + stride <= hi && slide(to + stride)) to += stride;
                        while (to + 1 <= hi && slide(to + 1)) ++to;
                        int const sum = from + to;
                        int const middle = (sum >= 0 ? sum : sum - 1) / 2;
                        if (middle == 0 || (to - from >= 12 && std::abs(middle) < (to - from) / 12)) continue;
                        // rounding may leave the height a hair off: a neighbour will do as well
                        int const spread = std::min(std::abs(middle) - 1, 6 * stride);
                        for (int n = 0; n <= 2 * spread; ++n) {
                            int const d = middle + ((n & 1) ? (n + 1) / 2 : -n / 2);
                            if (d < from || d > to) continue;
                            auto const g = slide(d);
                            int const end = b + std::max(d, 0) + 1;
                            if (!g) continue;
                            bool angleOnly = false;
                            if (!meets(*g, ref[static_cast<size_t>(std::max(d, 0))], plan, end, settle, &angleOnly)) {
                                if (angleOnly) break;
                                continue;
                            }
                            for (int t = a + std::min(d, 0); t < b + std::max(d, 0); ++t) {
                                uint8_t& v = plan[static_cast<size_t>(t)];
                                v = static_cast<uint8_t>((t >= a + d && t < b + d) == on ? (v | w.mask) : (v & ~w.mask));
                            }
                            edges[k] = a + d;
                            edges[k + 1] = b + d;
                            moves.emplace_back(a + std::min(d, 0), end + forgotten);
                            ++moved;
                            break;
                        }
                    }
                    if (moved == movedBefore) break;
                }
            }
            return moved;
        }
    }

    std::vector<uint8_t> tidyPlan(Game const& start, std::vector<uint8_t> const& inputs, double tps, int* removed,
                                  std::atomic<bool> const* cancel, double budgetSeconds, Game const* rejoin,
                                  std::function<void(double)> const& progress) {
        if (removed) *removed = 0;
        Stage const stage{&progress, 0.0, 1.0};
        std::vector<uint8_t> plan = inputs;
        int const size = static_cast<int>(plan.size());
        int const shortTicks = std::max(1, static_cast<int>(std::lround(0.15 * (tps > 0.0 ? tps : 240.0))));
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(budgetSeconds);
        int wanted = 0;
        if (!finishes(start, {}, plan, 0, wanted, cancel, rejoin)) return inputs;
        int absorbed = absorbBlips(start, plan, 0, shortTicks, shortTicks * 8, cancel,
                                   deadline - std::chrono::duration<double>(budgetSeconds * 0.4), stage.part(0.0, 0.25));
        // a turn that is not short may be needless too, where there is room
        absorbed += absorbBlips(start, plan, 0, shortTicks * 5 / 2, shortTicks * 16, cancel,
                                std::min(deadline, deadline - std::chrono::duration<double>(budgetSeconds * 0.3)),
                                stage.part(0.25, 0.35), true);
        int const smoothed = smoothWaves(start, plan, 0, tps, shortTicks, cancel, deadline, stage.part(0.35, 0.7));
        if (removed) *removed += absorbed + smoothed;

        // a swift stays only where the plan needs it
        {
            Game cur = start;
            PortalTally tally;
            for (int t = 0; t < size && !cur.died && !cur.completed && !isSet(cancel); ++t) {
                uint8_t& buttons = plan[static_cast<size_t>(t)];
                if (swiftOf(buttons)) {
                    uint8_t const swift = std::exchange(buttons, static_cast<uint8_t>(buttons & 3u));
                    int portals = 0;
                    if (std::chrono::steady_clock::now() < deadline &&
                        finishes(cur, tally, plan, t, portals, cancel, rejoin) && portals >= wanted) {
                        if (removed) ++*removed;
                    } else {
                        buttons = swift;
                    }
                }
                stepTick(cur, buttons);
                tally.note(cur);
            }
        }
        for (int bit = 0; bit < 2; ++bit) {
            uint8_t const mask = static_cast<uint8_t>(1u << bit);
            auto held = [&](std::vector<uint8_t> const& p, int t) { return (p[static_cast<size_t>(t)] & mask) != 0; };
            auto fill = [&](std::vector<uint8_t>& p, int a, int b, bool on) {
                for (int t = std::max(0, a); t < std::min(size, b); ++t)
                    p[static_cast<size_t>(t)] = static_cast<uint8_t>(on ? (p[static_cast<size_t>(t)] | mask)
                                                                        : (p[static_cast<size_t>(t)] & ~mask));
            };
            auto nextEdge = [&](int t) {
                for (int u = std::max(1, t); u < size; ++u)
                    if (held(plan, u) != held(plan, u - 1)) return u;
                return size;
            };
            Game cur = start;
            PortalTally tally;
            int curTick = 0;
            for (int a = nextEdge(1); a < size && !isSet(cancel);) {
                if (std::chrono::steady_clock::now() > deadline) break;
                stage.part(0.7 + bit * 0.15, 0.85 + bit * 0.15).at(a, size);
                int const b = nextEdge(a + 1);
                int const len = b - a;
                if (b >= size || len > shortTicks) {
                    a = b;
                    continue;
                }
                // [a, b) is a short run: flip it, and move the edge after or before it to keep about the same hold time
                bool const on = held(plan, a);
                int const c = nextEdge(b + 1);
                int const first = std::max(curTick, a - len);
                for (; curTick < first && !cur.died && !cur.completed; ++curTick) {
                    stepTick(cur, plan[static_cast<size_t>(curTick)]);
                    tally.note(cur);
                }
                bool kept = false;
                for (int shift : {len, len / 2, 0, -len}) {
                    std::vector<uint8_t> variant = plan;
                    fill(variant, a, b, !on);
                    // the run after [a, b) has the value `on` flipped back: give it `shift` ticks less or more
                    if (shift > 0 && c < size) {
                        if (c - shift <= b) continue;
                        fill(variant, c - shift, c, held(plan, std::min(size - 1, c)));
                    } else if (shift < 0) {
                        if (a + shift <= curTick) continue;
                        fill(variant, a + shift, a, !on);
                    }
                    if (!sameSwifts(plan, variant, curTick, c)) continue;
                    int portals = 0;
                    // the button held after the chunk must not change under what follows
                    if (rejoin && variant.back() != inputs.back()) continue;
                    if (finishesLike(cur, tally, variant, plan, curTick, wanted, portals, cancel, rejoin) && portals >= wanted) {
                        plan = std::move(variant);
                        if (removed) ++*removed;
                        kept = true;
                        break;
                    }
                }
                a = kept ? nextEdge(first + 1) : b;
            }
        }
        if (int portals = 0; !finishes(start, {}, plan, 0, portals, cancel, rejoin)) {
            if (removed) *removed = 0;
            return inputs;
        }
        return plan;
    }

    int lengthenTaps(Game const& start, std::vector<uint8_t>& plan, double tps, int minPressGap, std::atomic<bool> const* cancel) {
        int const size = static_cast<int>(plan.size());
        double const rate = tps > 0.0 ? tps : 240.0;
        int const want = std::max(2, static_cast<int>(std::lround(rate * 0.07)));
        int const settle = std::max(8, static_cast<int>(std::lround(rate * 0.5)));
        int changed = 0;
        for (int bit = 0; bit < 2; ++bit) {
            uint8_t const mask = static_cast<uint8_t>(1u << bit);
            auto held = [&](int t) { return (plan[static_cast<size_t>(t)] & mask) != 0; };
            // a button let go for a moment only to press it again: let go earlier
            {
                Game cur = start;
                int curTick = 0;
                int press = 0;
                for (int t = 1; t < size && !isSet(cancel); ++t) {
                    if (held(t) && !held(t - 1)) press = t;
                    if (held(t) || !held(t - 1)) continue;
                    int next = t;
                    while (next < size && !held(next)) ++next;
                    int const first = std::max({curTick, next - want, press + std::min(want, (next - press) / 2)});
                    if (next >= size || next - t >= want || first >= t) continue;
                    for (; curTick < first && !cur.died && !cur.completed; ++curTick) stepTick(cur, plan[static_cast<size_t>(curTick)]);
                    if (cur.died || cur.completed) break;
                    if (std::any_of(plan.begin() + first, plan.begin() + next + 1, [](uint8_t v) { return swiftOf(v) != 0; })) continue;
                    Game same = cur;
                    run(same, plan, first, next + 1, cancel);
                    int const step = std::max(1, (t - first) / 6);
                    for (int release = first; release < t; release += step) {
                        Game earlier = cur;
                        for (int k = first; k <= next; ++k) {
                            uint8_t const v = plan[static_cast<size_t>(k)];
                            stepTick(earlier, static_cast<uint8_t>(k >= release && k < t ? (v & ~mask) : v));
                        }
                        if (earlier.died || same.died || !meets(earlier, same, plan, next + 1, settle)) continue;
                        for (int k = release; k < t; ++k) plan[static_cast<size_t>(k)] &= static_cast<uint8_t>(~mask);
                        ++changed;
                        break;
                    }
                    t = next - 1;
                }
            }
            Game cur = start;
            int curTick = 0;
            for (int t = 0; t < size && !isSet(cancel);) {
                if (!held(t)) {
                    ++t;
                    continue;
                }
                int release = t;
                while (release < size && held(release)) ++release;
                int next = release;
                while (next < size && !held(next)) ++next;
                int const press = t;
                t = release;
                // the button has to be up for a while before the next press
                int const most = std::min(press + want, next < size ? next - std::max({1, minPressGap, want / 2}) : size - 1);
                if (release - press >= want || most <= release) continue;
                for (; curTick < release && !cur.died && !cur.completed; ++curTick) stepTick(cur, plan[static_cast<size_t>(curTick)]);
                if (cur.died || cur.completed) break;
                if (std::any_of(plan.begin() + press, plan.begin() + most, [](uint8_t v) { return swiftOf(v) != 0; })) continue;
                // as long as it can be: the longest hold that changes nothing afterwards
                Game longer = cur;
                Game same = cur;
                int best = release;
                for (int end = release; end < most; ++end) {
                    uint8_t const v = plan[static_cast<size_t>(end)];
                    stepTick(longer, static_cast<uint8_t>(v | mask));
                    stepTick(same, v);
                    if (longer.died || same.died || longer.completed || same.completed || longer.p1.y != same.p1.y || longer.p2.y != same.p2.y) break;
                    if (((end + 1 - release) % std::max(1, want / 8) == 0 || end + 1 == most) && meets(longer, same, plan, end + 1, settle))
                        best = end + 1;
                }
                if (best == release) continue;
                for (int k = release; k < best; ++k) plan[static_cast<size_t>(k)] |= mask;
                ++changed;
                t = best;
            }
        }
        return changed;
    }

    int centerWaves(Game const& start, std::vector<uint8_t>& inputs, double tps, int minPressGap, double budgetSeconds,
                    std::atomic<bool> const* cancel, std::function<void(double)> const& progress) {
        std::vector<uint8_t> plan = inputs;
        int const moved = centerLines(start, plan, 0, tps > 0.0 ? tps : 240.0, std::max(1, minPressGap), cancel,
                                      std::chrono::steady_clock::now() + std::chrono::duration<double>(budgetSeconds), Stage{&progress, 0.0, 1.0});
        if (moved == 0 || isSet(cancel)) return 0;
        // the whole plan once more: it has to end as it did
        Game before = start;
        Game after = start;
        run(before, inputs, 0, static_cast<int>(inputs.size()), cancel);
        run(after, plan, 0, static_cast<int>(plan.size()), cancel);
        if (isSet(cancel) || after.died != before.died || after.completed != before.completed) return 0;
        inputs = std::move(plan);
        return moved;
    }

    void polishChunk(Game const& start, std::vector<uint8_t>& inputs, int first, bool tidy, bool center, int minPressGap,
                     double tps, double tidySeconds, std::atomic<bool> const* cancel) {
        int const size = static_cast<int>(inputs.size());
        if ((!tidy && !center) || first < 0 || size - first < 4) return;
        Game from = start;
        run(from, inputs, 0, first, cancel);
        if (from.died || from.completed) return;
        std::vector<uint8_t> const tail(inputs.begin() + first, inputs.end());
        Game end = from;
        run(end, tail, 0, size - first, cancel);
        if (end.died) return;
        trigFillHashes(end);
        std::vector<uint8_t> out = tail;
        if (tidy) out = tidyPlan(from, out, tps, nullptr, cancel, tidySeconds, &end);
        if (center) {
            RobustOptions opt;
            opt.minPressGap = std::max(1, minPressGap);
            opt.tps = tps;
            opt.waves = false;
            centerWaves(from, out, tps, opt.minPressGap, tidySeconds, cancel);
            std::vector<uint8_t> centered = robustifyPlan(from, out, opt, nullptr, cancel);
            Game g = from;
            run(g, centered, 0, static_cast<int>(centered.size()), cancel);
            trigFillHashes(g);
            if (centered.size() == out.size() && centered.back() == tail.back() && !g.died && samePhys(g, end))
                out = std::move(centered);
        }
        lengthenTaps(from, out, tps, std::max(1, minPressGap), cancel);
        if (out.back() != tail.back()) return;
        if (!isSet(cancel)) std::copy(out.begin(), out.end(), inputs.begin() + first);
    }

    std::vector<uint8_t> robustifyPlan(Game const& start, std::vector<uint8_t> const& inputs, RobustOptions const& opt, RobustReport* report, std::atomic<bool> const* cancel) {
        int const planSize = static_cast<int>(inputs.size());
        int const startTick = start.tick;
        double const tps = (opt.tps > 0.0 && std::isfinite(opt.tps)) ? opt.tps
                         : (start.world && start.world->tps > 0.0 ? start.world->tps : 240.0);
        double const tpsScale = (tps == 240.0) ? 1.0 : (tps / 240.0);
        auto scaleTicks = [tpsScale](int t240) {
            if (tpsScale == 1.0) return t240;
            return std::max(1, static_cast<int>(std::llround(static_cast<double>(t240) * tpsScale)));
        };
        int const recHorizon = scaleTicks(std::max(16, opt.recoveryHorizon));
        int const maxShiftScaled = scaleTicks(std::max(1, opt.maxShift));
        int const settleScaled = scaleTicks(std::max(1, opt.settle));
        int const maxHorizonScaled = scaleTicks(std::max(1, opt.maxHorizon));

        Walk walk;
        RobustReport& rep = walk.rep;
        std::vector<Seg>& segs = walk.segs;
        std::vector<uint8_t>& plan = walk.plan;
        Game& cur = walk.cur;
        int& curTick = walk.curTick;
        segs = extractSegs(inputs);
        plan = inputs;
        cur = start;
        auto buildEdges = [&](std::vector<Seg> const& s) {
            std::vector<Edge> out;
            for (size_t k = 0; k < s.size(); ++k) {
                out.push_back(Edge{s[k].a, static_cast<int>(k), true});
                if (s[k].b < planSize) out.push_back(Edge{s[k].b, static_cast<int>(k), false});
            }
            std::sort(out.begin(), out.end(), [](Edge const& x, Edge const& y) { return x.pos != y.pos ? x.pos < y.pos : x.seg < y.seg; });
            return out;
        };
        std::vector<Edge>& edges = walk.edges;
        edges = buildEdges(segs);
        auto setSeg = [&](std::vector<uint8_t>& p, Seg const& sg, bool on) {
            uint8_t const mask = static_cast<uint8_t>(1u << sg.bit);
            for (int t = std::max(0, sg.a); t < std::min(planSize, sg.b); ++t) {
                if (on)
                    p[static_cast<size_t>(t)] |= mask;
                else
                    p[static_cast<size_t>(t)] &= static_cast<uint8_t>(~mask);
            }
        };
        double windowSum = 0;
        int windowCount = 0;
        int minWindow = 1 << 30;
        std::vector<int>& pressWindow = walk.pressWindow;
        pressWindow.assign(segs.size(), -1);
        int& skipUntil = walk.skipUntil;
        std::optional<Game> original;
        if (opt.recoverySafe) {
            original = start;
            run(*original, inputs, 0, planSize, cancel);
        }

        if (opt.threads > 1) g_spillEnabled.store(true, std::memory_order_relaxed);
        Crew crew(opt.threads, opt.threadInit, cancel);
        // widest range of shifts around 0 that all pass `ok`
        auto windowOf = [&](int lo, int hi, auto const& ok) {
            std::vector<int> shifts;
            for (int d = 1; d <= std::max(-lo, hi); ++d) {
                if (-d >= lo) shifts.push_back(-d);
                if (d <= hi) shifts.push_back(d);
            }
            std::atomic<int> failLo{lo - 1};
            std::atomic<int> failHi{hi + 1};
            crew.probe(static_cast<int>(shifts.size()), [&](int k) {
                int const shift = shifts[static_cast<size_t>(k)];
                if (shift <= failLo.load() || shift >= failHi.load() || ok(shift)) return;
                std::atomic<int>& fail = shift < 0 ? failLo : failHi;
                int seen = fail.load();
                while (std::abs(shift) < std::abs(seen) && !fail.compare_exchange_weak(seen, shift)) {}
            });
            return std::pair<int, int>{failLo.load() + 1, failHi.load() - 1};
        };

        size_t& ei = walk.ei;
        auto const startTime = std::chrono::steady_clock::now();
        for (;; ++ei) {
            if (opt.budgetSeconds > 0.0 &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count() > opt.budgetSeconds)
                ei = std::max(ei, edges.size());
            if (opt.progress && ei < edges.size() && ei % 16 == 0) opt.progress(static_cast<double>(edges[ei].pos) / std::max(1, planSize));
            if (crew.rollBack(walk, ei >= edges.size())) continue;
            if (isSet(cancel) || ei >= edges.size()) break;
            Edge const e = edges[ei];
            if (e.pos < skipUntil) continue;
            Seg& seg = segs[static_cast<size_t>(e.seg)];
            bool const press = e.press;
            int const pos = press ? seg.a : seg.b;

            int prevEnd = -1000000;
            int prevStart = -1000000;
            int nextStart = 1000000;
            for (size_t j = 0; j < segs.size(); ++j) {
                if (static_cast<int>(j) == e.seg) continue;
                Seg const& other = segs[j];
                if (other.bit != seg.bit) continue;
                if (other.a < seg.a) {
                    prevEnd = std::max(prevEnd, other.b);
                    prevStart = std::max(prevStart, other.a);
                } else {
                    nextStart = std::min(nextStart, other.a);
                }
            }

            int lo = -maxShiftScaled;
            int hi = maxShiftScaled;
            if (press) {
                int const gapPrev = std::min(opt.minPressGap, std::max(1, seg.a - prevStart));
                int const gapNext = std::min(opt.minPressGap, std::max(1, nextStart - seg.a));
                lo = std::max(lo, prevEnd + 1 - seg.a);
                lo = std::max(lo, prevStart + gapPrev - seg.a);
                if (opt.recoverySafe) {
                    hi = std::min(hi, nextStart - std::max(1, gapNext) - seg.a);
                    hi = std::min(hi, planSize - 2 - seg.a);
                } else {
                    hi = std::min(hi, seg.b - 1 - seg.a);
                    hi = std::min(hi, nextStart - gapNext - seg.a);
                }
            } else {
                lo = std::max(lo, seg.a + 1 - seg.b);
                hi = std::min(hi, nextStart - 1 - seg.b);
            }
            lo = std::max(lo, curTick - pos);
            if (hi < 0) hi = 0;
            if (lo > 0) lo = 0;
            if (lo == hi) continue;

            int nextEdge = 1000000;
            for (Edge const& f : edges) {
                if (f.seg == e.seg && (f.press == press || press)) continue;
                Seg const& other = segs[static_cast<size_t>(f.seg)];
                int const otherPos = f.press ? other.a : other.b;
                if (otherPos > pos + hi) nextEdge = std::min(nextEdge, otherPos);
            }
            int const lastTouched = pos + hi;
            int compareTick = std::min(lastTouched + settleScaled, pos + maxHorizonScaled);
            if (nextEdge < 1000000) compareTick = std::min(compareTick, nextEdge);
            compareTick = std::min(compareTick, planSize);
            bool const canExact = compareTick > lastTouched;
            if (!canExact && !opt.recoverySafe) continue;

            int const firstTouched = pos + lo;
            run(cur, plan, curTick, firstTouched, cancel);
            curTick = firstTouched;
            if (cur.died || cur.completed) {
                ei = edges.size() - 1;
                continue;
            }
            if (!opt.waves && (seg.bit == 1 ? cur.p2 : cur.p1).isDart) continue;
            trigFillHashes(cur);
            auto buildVariant = [&](int shift, Seg& shiftedOut) {
                std::vector<uint8_t> variant = plan;
                shiftedOut = seg;
                if (press) {
                    shiftedOut.a += shift;
                    if (shiftedOut.a >= shiftedOut.b) shiftedOut.b = std::min(nextStart - 1, shiftedOut.a + 1);
                } else {
                    shiftedOut.b += shift;
                }
                if (shiftedOut.b <= shiftedOut.a) return std::vector<uint8_t>{};
                setSeg(variant, seg, false);
                setSeg(variant, shiftedOut, true);
                if (!sameSwifts(plan, variant, std::min(seg.a, shiftedOut.a), std::max(seg.b, shiftedOut.b)))
                    return std::vector<uint8_t>{};
                return variant;
            };

            int windowLo = 0;
            int windowHi = 0;
            int width = 1;
            bool anyConverged = false;
            bool exactOk = false;

            if (canExact) {
                Game ref = cur;
                run(ref, plan, firstTouched, compareTick, cancel);
                if (ref.died) continue;
                exactOk = true;
                trigFillHashes(ref);

                std::tie(windowLo, windowHi) = windowOf(lo, hi, [&](int shift) {
                    Seg shifted{};
                    std::vector<uint8_t> const variant = buildVariant(shift, shifted);
                    if (variant.empty()) return false;
                    Game g = cur;
                    run(g, variant, firstTouched, compareTick, cancel);
                    return !g.died && samePhys(g, ref);
                });
                width = windowHi - windowLo + 1;
                anyConverged = width > 1;
            }

            // Use recovery-safe probing when requested and the exact-rejoin window is narrow or non-converging.
            if (opt.recoverySafe && (!anyConverged || width <= 2)) {
                int const targetTick = std::min(planSize, std::max(pos + hi + 1, pos + recHorizon));
                if (targetTick <= firstTouched) continue;
                std::vector<Game> refStates;
                std::vector<RefFrame> refFrames;
                refStates.reserve(static_cast<size_t>(targetTick - firstTouched + 1));
                refFrames.reserve(static_cast<size_t>(targetTick - firstTouched + 1));
                std::vector<int> watchIdx;
                std::vector<int> activatedSoFar;
                Game refFull = cur;
                auto pushFrame = [&](Game const& gg) {
                    if (exactOk == false && gg.died) return;
                    refStates.push_back(gg);
                    trigFillHashes(gg);
                    RefFrame rf;
                    rf.x = gg.p1.x;
                    rf.y = gg.p1.y;
                    rf.vy = gg.p1.yVelocity;
                    rf.mode = playerModeBits(gg.p1);
                    rf.grav = gg.p1.isUpsideDown;
                    rf.dual = gg.isDualMode;
                    rf.completed = gg.completed;
                    for (int idx : watchIdx)
                        if (objActivated(gg, idx) &&
                            std::find(activatedSoFar.begin(), activatedSoFar.end(), idx) == activatedSoFar.end())
                            activatedSoFar.push_back(idx);
                    rf.activated = activatedSoFar;
                    refFrames.push_back(std::move(rf));
                };
                if (refFull.world) {
                    float const wx0 = refFull.p1.x - 120.f;
                    float const wx1 = refFull.p1.x + static_cast<float>(targetTick - firstTouched) * 5.0f + 400.f;
                    for (size_t oi = 0; oi < refFull.world->objs.size(); ++oi) {
                        Obj const& o = refFull.world->objs[oi];
                        if ((o.isPortal() || o.isSpeedPortal() || o.isRing() || o.isPad()) &&
                            o.rect.maxX() >= wx0 && o.rect.x <= wx1 && !objActivated(refFull, static_cast<int>(oi))) {
                            watchIdx.push_back(static_cast<int>(oi));
                        }
                    }
                }
                pushFrame(refFull);
                bool refDied = false;
                for (int t = firstTouched; t < targetTick && !refFull.completed && !isSet(cancel); ++t) {
                    stepTick(refFull, t < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(t)] : 0);
                    if (refFull.died) {
                        refDied = true;
                        break;
                    }
                    pushFrame(refFull);
                }
                if (refDied) continue;
                int const effTarget = firstTouched + static_cast<int>(refFrames.size()) - 1;
                if (effTarget <= pos) continue;

                std::vector<RecTail> recTails(static_cast<size_t>(hi - lo + 1));
                auto const [rLo, rHi] = windowOf(lo, hi, [&](int shift) {
                    Seg shifted{};
                    std::vector<uint8_t> const variant = buildVariant(shift, shifted);
                    if (variant.empty()) return false;
                    int const edgePos = press ? shifted.a : shifted.b;
                    int const lockEnd = std::min(effTarget, edgePos + 1);
                    int const initLp = press ? shifted.a : prevStart;
                    RecTail& rt = recTails[static_cast<size_t>(shift - lo)];
                    rt = findRecovery(cur, firstTouched, lockEnd, effTarget, plan, variant, seg.bit, initLp,
                                      opt.minPressGap, opt.recoveryBeam, refStates, refFrames, cancel);
                    // finding back to the plan with more clicks than before is no gain: a click added is a click to hit
                    if (rt.ok && rt.spliced) {
                        std::vector<uint8_t> whole = variant;
                        for (size_t k = 0; k < rt.inputs.size(); ++k) {
                            int const t = rt.startTick + static_cast<int>(k);
                            if (t >= 0 && t < planSize) whole[static_cast<size_t>(t)] = rt.inputs[k];
                        }
                        auto changes = [&](std::vector<uint8_t> const& p) {
                            int n = 0;
                            int const end = std::min(planSize, std::max(rt.endTick, rt.startTick + static_cast<int>(rt.inputs.size())) + 1);
                            for (int t = std::max(1, firstTouched); t < end; ++t)
                                n += ((p[static_cast<size_t>(t)] ^ p[static_cast<size_t>(t - 1)]) >> seg.bit) & 1;
                            return n;
                        };
                        if (changes(whole) > changes(plan)) rt.ok = false;
                    }
                    return rt.ok;
                });
                int const rWidth = rHi - rLo + 1;
                if (rWidth > 1) {
                    windowLo = rLo;
                    windowHi = rHi;
                    width = rWidth;
                    ++rep.recoveryUsed;
                    if (press) pressWindow[static_cast<size_t>(e.seg)] = width;
                    if (!press && width == 1) ++rep.narrowRelease;

                    int const sum = windowLo + windowHi;
                    int const center = (sum >= 0 ? sum : sum - 1) / 2;
                    if (opt.apply && center != 0) {
                        Seg shifted{};
                        std::vector<uint8_t> cand = buildVariant(center, shifted);
                        RecTail const& rt = recTails[static_cast<size_t>(center - lo)];
                        if (!cand.empty() && rt.ok) {
                            if (rt.spliced) {
                                for (size_t k = 0; k < rt.inputs.size(); ++k) {
                                    int const t = rt.startTick + static_cast<int>(k);
                                    if (t >= 0 && t < planSize) cand[static_cast<size_t>(t)] = rt.inputs[k];
                                }
                            }
                            auto tail = std::make_shared<TailCheck>();
                            tail->g = cur;
                            tail->old = cur;
                            tail->matchEnd = !original->completed;
                            tail->last = static_cast<int>(std::mismatch(cand.rbegin(), cand.rend(), plan.rbegin()).first.base() - cand.begin());
                            tail->plan = cand;
                            tail->from = tail->tick = firstTouched;
                            tail->before = walk;
                            crew.check(std::move(tail));
                            plan = std::move(cand);
                            ++rep.moved;
                            ++rep.recoveryCentered;
                            if (rt.spliced) {
                                skipUntil = std::max(skipUntil, rt.endTick);
                                int const prevSegCount = static_cast<int>(segs.size());
                                std::vector<int> oldWins;
                                oldWins.reserve(pressWindow.size());
                                std::vector<std::pair<int, int>> savedWins;
                                for (size_t sk = 0; sk < segs.size(); ++sk)
                                    if (pressWindow[sk] >= 0) savedWins.emplace_back(segs[sk].a, pressWindow[sk]);
                                segs = extractSegs(plan);
                                pressWindow.assign(segs.size(), -1);
                                for (auto const& [pa, pw] : savedWins) {
                                    for (size_t sk = 0; sk < segs.size(); ++sk) {
                                        if (segs[sk].a == pa && pressWindow[sk] < 0) {
                                            pressWindow[sk] = pw;
                                            break;
                                        }
                                    }
                                }
                                (void)prevSegCount;
                                edges = buildEdges(segs);
                                // Reset loop index so we advance cleanly past skipUntil.
                                ei = 0;
                                while (ei < edges.size() && edges[ei].pos < skipUntil) ++ei;
                                --ei;
                            } else {
                                seg = shifted;
                            }
                        }
                    }
                    continue;
                }
            }

            if (!anyConverged) {
                bool const fly = cur.p1.isShip || cur.p1.isDart || cur.p1.isBird || cur.p1.isSwing;
                if (fly) continue;
            }
            if (press) pressWindow[static_cast<size_t>(e.seg)] = width;
            if (!press && width == 1) ++rep.narrowRelease;

            int const sum = windowLo + windowHi;
            int const center = (sum >= 0 ? sum : sum - 1) / 2;
            if (opt.apply && center != 0) {
                Seg shifted = seg;
                if (press) {
                    shifted.a += center;
                    if (shifted.a >= shifted.b) shifted.b = std::min(nextStart - 1, shifted.a + 1);
                } else {
                    shifted.b += center;
                }
                if (shifted.b > shifted.a) {
                    setSeg(plan, seg, false);
                    setSeg(plan, shifted, true);
                    seg = shifted;
                    ++rep.moved;
                }
            }
        }

        for (size_t k = 0; k < segs.size(); ++k) {
            ++rep.segments;
            int const window = pressWindow[k];
            rep.windows.push_back(window);
            if (window < 0) {
                ++rep.noConverge;
                continue;
            }
            windowSum += window;
            ++windowCount;
            minWindow = std::min(minWindow, window);
            if (window == 1) ++rep.narrow;
        }
        (void)startTick;
        rep.avgWindow = windowCount ? windowSum / windowCount : 0.0;
        rep.minWindow = windowCount ? minWindow : 0;

        std::vector<uint8_t> result = plan;
        if (rep.moved > 0) {
            if (!original) {
                original = start;
                run(*original, inputs, 0, planSize, cancel);
            }
            Game changed = start;
            run(changed, plan, 0, planSize, cancel);
            bool const okFinal = !isSet(cancel) && !changed.died && (changed.completed == original->completed) &&
                                 (original->completed || samePhys(*original, changed));
            if (!okFinal) {
                result = inputs;
                rep.moved = 0;
                rep.recoveryCentered = 0;
                rep.validated = false;
            } else {
                rep.validated = true;
            }
        } else {
            rep.validated = true;
        }
        if (report) *report = rep;
        return result;
    }

}
