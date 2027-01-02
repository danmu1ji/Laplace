// WebAssembly realtime macro playback & hitbox renderer for browser preview (gdmacrolist.com).
// Compiles cleanly with Emscripten (-sDYNAMIC_EXECUTION=0 -sALLOW_MEMORY_GROWTH=1 -ffp-contract=off -fno-fast-math).
// Exposes a pure C ABI wrapped by an ES module (laplace_preview.js).

#include "../sim/gd.hpp"
#include "../sim/k4_loader.hpp"
#include "../sim/swift.hpp"
#include "render.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define LP_EXPORT extern "C" EMSCRIPTEN_KEEPALIVE
#else
#define LP_EXPORT extern "C"
#endif

namespace {

    // loadMacro: find the frame offset by itself
    constexpr int kAutoFrameOffset = INT32_MIN;

    std::string jsonEscape(std::string_view s) {
        std::string out;
        out.reserve(s.size() + 8);
        for (unsigned char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof buf, "\\u%04x", c);
                        out += buf;
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
                    break;
            }
        }
        return out;
    }

    void setupGame(ap::sim::Game& g, ap::sim::World const& w) {
        g = ap::sim::Game{};
        g.world = &w;
        g.twoPlayerMode = w.twoPlayer;
        g.disableCameraGridSnap = w.gridSnapOff;
        g.enable22Changes = w.enable22;
        g.startX = w.startX;
        g.startY = w.startY;
        g.reset();
    }

    // Option routeP2ToP1 of loadMacro: who gets the inputs of player 2 when there is no second player to take them.
    // - Two player mode off: player 1, event by event. This is what the game's handleButton (win 0x33c5b0) does.
    // - Two player mode on: player 2 while dual is on. Outside dual the game ignores player 2; here player 1 gets the press.
    //   The release goes where the press went, and never ends a hold that player 1's own button started or took over.
    struct InputRouter {
        struct Event {
            int tick;
            int button;  // 1 jump, 2 left, 3 right
            bool p2;
            bool down;
        };

        bool twoPlayer = false;

        // the inputs of one tick, in order. Returns the buttons of the tick, `plat` gets the left and right buttons.
        uint8_t tick(Event const* events, size_t count, bool dual, uint8_t& plat) {
            uint8_t const before = static_cast<uint8_t>((keys[0].held[0] ? 1 : 0) | (keys[0].held[1] ? 2 : 0));
            out.clear();
            bool const toP2 = twoPlayer && dual;
            // the same swift recorded for both players is one swift
            std::string seq[2];
            for (size_t i = 0; i < count; ++i)
                if (events[i].button == 1) seq[events[i].p2 ? 1 : 0] += events[i].down ? 'h' : 'r';
            bool const mirrored = !toP2 && seq[0].size() > 1 && seq[0] == seq[1];
            for (size_t i = 0; i < count; ++i) {
                Event const& e = events[i];
                Key& key = keys[e.button - 1];
                if (e.p2 && e.button == 1 && mirrored) {
                    key.pressWentTo = Nobody;
                    continue;
                }
                if (!e.p2 || !twoPlayer) {
                    set(key, e, 0);
                    key.startedByP2 = false;
                } else if (e.down) {
                    if (toP2) {
                        key.pressWentTo = P2;
                        set(key, e, 1);
                    } else if (key.held[0]) {
                        key.pressWentTo = Nobody;
                    } else {
                        key.pressWentTo = P1;
                        key.startedByP2 = true;
                        set(key, e, 0);
                    }
                } else {
                    if (key.pressWentTo == P2) set(key, e, 1);
                    if (key.pressWentTo == P1 && key.startedByP2) set(key, e, 0);
                    key.pressWentTo = Nobody;
                }
            }
            plat = static_cast<uint8_t>((keys[1].held[0] ? 1 : 0) | (keys[2].held[0] ? 2 : 0) | (keys[1].held[1] ? 4 : 0) | (keys[2].held[1] ? 8 : 0));
            return out.empty() ? before : ap::sim::tickButtons(out.data(), out.size(), before);
        }

    private:
        enum Target { Nobody, P1, P2 };
        struct Key {
            bool held[2] = {false, false};
            Target pressWentTo = Nobody;  // the last press of player 2
            bool startedByP2 = false;     // player 1's hold comes from player 2's button
        };

        void set(Key& key, Event const& e, int player) {
            if (key.held[player] == e.down) return;
            key.held[player] = e.down;
            if (e.button == 1) out.push_back(ap::sim::InputEvent{e.tick, e.down, player == 1});
        }

        Key keys[3];
        std::vector<ap::sim::InputEvent> out;
    };

    struct PreviewSession {
        ap::sim::World world;
        ap::sim::Game startGame;
        ap::sim::Game liveGame;
        bool hasLevel = false;
        bool hasMacro = false;

        int objectCount = 0;
        int gameplayObjects = 0;
        int unsupportedObjects = 0;
        std::string levelWarning;

        double tps = 240.0;
        enum SeedMode { SeedNone = 0, SeedOnReset = 1, SeedEveryTick = 2 };
        int seedMode = SeedNone;
        uint32_t seed = 0;
        std::vector<uint8_t> plan;
        std::vector<uint8_t> platMove;  // bit 0: p1 left, bit 1: p1 right, bit 2: p2 left, bit 3: p2 right
        int totalTicks = 0;
        double totalSeconds = 0.0;

        // Pre-pass trajectory for ribbon & click/release/swift markers
        std::vector<float> allX1, allY1, allX2, allY2;
        std::vector<uint8_t> allDual;
        std::vector<uint8_t> allBtn;
        struct ClickEv { int tick; float x, y; bool press, p2; };
        struct SwiftEv { int tick; float x, y; bool p2; std::string seq; };
        std::vector<ClickEv> clicks;
        std::vector<SwiftEv> swifts;
        std::vector<int> renderObjs;

        // Render options (defaults match gdmacrolist preview spec)
        int width = 960;
        int height = 600;
        double playerHitboxThickness = 3.0;
        double trailIntervalSeconds = 0.05;
        bool showHud = true;
        bool showHitboxes = true;
        bool showObjects = true;
        bool showTrail = true;
        bool showInputs = true;
        bool hitboxTrail = true;

        // Live playback state
        int curTick = 0;
        double curSeconds = 0.0;
        double nextTrailTime = 0.0;
        bool trailDirty = true;
        float camY = 105.f;
        float camZoom = 1.f;
        int lastSwiftTick[2] = {-1000000, -1000000};
        std::string lastSwiftSeq[2];
        std::vector<ap::render::detail::HitboxStamp> trailP1;
        std::vector<ap::render::detail::HitboxStamp> trailP2;

        // Output buffers
        ap::render::detail::Canvas cv;
        std::vector<uint8_t> rgba;
        std::string lastJson;

        PreviewSession() { ensureBuffers(); }

        void ensureBuffers() {
            if (cv.w != width || cv.h != height) {
                cv = ap::render::detail::Canvas(width, height);
            }
            size_t const want = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
            if (rgba.size() != want) rgba.assign(want, 0);
        }

        // one tick, with the random seed a bot holds fixed (see loadMacro)
        void step(ap::sim::Game& g, uint8_t b) const {
            if (seedMode == SeedEveryTick) g.rng = seed;
            ap::sim::stepTick(g, b);
        }

        void applyPlatformerInput(ap::sim::Game&, int) {
            // Classic-mode simulator; platformer directional buttons are stored in platMove for metadata only.
        }

        void noteInputTick(int t, uint8_t b, bool dual, bool& tap1, bool& tap2) {
            if (b & 1u) tap1 = true;
            if (world.twoPlayer ? ((b & 2u) != 0) : ((b & 1u) != 0)) tap2 = true;
            if (ap::sim::SwiftSeq const* sw = ap::sim::swiftOf(b)) {
                if (!sw->p1.empty()) {
                    lastSwiftTick[0] = t;
                    lastSwiftSeq[0] = ap::render::detail::swiftTag(sw->p1);
                    if (!world.twoPlayer && dual) {
                        lastSwiftTick[1] = t;
                        lastSwiftSeq[1] = lastSwiftSeq[0];
                    }
                }
                if (world.twoPlayer && !sw->p2.empty()) {
                    lastSwiftTick[1] = t;
                    lastSwiftSeq[1] = ap::render::detail::swiftTag(sw->p2);
                }
            }
        }

        void recordTrailIfDue(int t, ap::sim::Game const& gs) {
            if (!showHitboxes || !hitboxTrail || !(trailIntervalSeconds > 0.0)) return;
            double const simTime = static_cast<double>(t) / tps;
            if (simTime + 1e-9 < nextTrailTime) return;
            trailP1.push_back(ap::render::detail::makeStamp(t, gs.p1));
            if (gs.isDualMode) trailP2.push_back(ap::render::detail::makeStamp(t, gs.p2));
            while (nextTrailTime <= simTime + 1e-9) nextTrailTime += trailIntervalSeconds;
        }

        void resetPlayback() {
            liveGame = startGame;
            curTick = 0;
            curSeconds = 0.0;
            nextTrailTime = 0.0;
            trailDirty = false;
            trailP1.clear();
            trailP2.clear();
            lastSwiftTick[0] = -1000000;
            lastSwiftTick[1] = -1000000;
            lastSwiftSeq[0].clear();
            lastSwiftSeq[1].clear();
            camY = liveGame.p1.y;
            camZoom = liveGame.cameraZoom > 0.1f ? liveGame.cameraZoom : 1.f;
            if (hasLevel) recordTrailIfDue(0, liveGame);
        }

        void updateCameraStep() {
            float targetY = liveGame.isDualMode ? 0.5f * (liveGame.p1.y + liveGame.p2.y) : liveGame.p1.y;
            if (liveGame.hasModeGround) {
                float const lo = ap::sim::getMinPortalY(liveGame);
                float const hi = ap::sim::getMaxPortalY(liveGame);
                if (hi > lo) targetY = 0.5f * (lo + hi);
            }
            float const targetZoom = (liveGame.cameraZoom > 0.1f ? liveGame.cameraZoom : 1.f);
            camY += (targetY - camY) * 0.18f;
            camZoom += (targetZoom - camZoom) * 0.15f;
        }

        char const* loadLevel(std::string_view k4, std::string_view metaJson) {
            hasLevel = false;
            hasMacro = false;
            plan.clear();
            platMove.clear();
            allX1.clear(); allY1.clear(); allX2.clear(); allY2.clear();
            allDual.clear(); allBtn.clear();
            clicks.clear(); swifts.clear();
            renderObjs.clear();
            totalTicks = 0;
            totalSeconds = 0.0;

            ap::sim::K4LoadResult const r = ap::sim::loadLevelFromK4(k4, metaJson, world);
            if (!r.ok) {
                lastJson = "{\"ok\":false,\"error\":\"" + jsonEscape(r.error.empty() ? "failed to parse k4 level" : r.error) + "\"}";
                return lastJson.c_str();
            }

            objectCount = r.objectCount;
            gameplayObjects = r.gameplayObjects;
            unsupportedObjects = r.unsupportedObjects;
            levelWarning = r.warning;

            renderObjs.reserve(world.objs.size());
            for (size_t i = 0; i < world.objs.size(); ++i) {
                if (ap::render::detail::isRenderableObject(world.objs[i]))
                    renderObjs.push_back(static_cast<int>(i));
            }

            tps = world.tps > 0.0 ? world.tps : 240.0;
            setupGame(startGame, world);
            hasLevel = true;
            resetPlayback();

            char buf[256];
            std::snprintf(buf, sizeof buf,
                          "{\"ok\":true,\"objectCount\":%d,\"gameplayObjects\":%d,\"unsupportedObjects\":%d",
                          objectCount, gameplayObjects, unsupportedObjects);
            lastJson = buf;
            if (!levelWarning.empty()) {
                lastJson += ",\"warning\":\"" + jsonEscape(levelWarning) + "\"";
            }
            lastJson += "}";
            return lastJson.c_str();
        }

        char const* loadMacro(double framerate, int32_t const* frames, uint8_t const* players,
                              uint8_t const* buttons, uint8_t const* downs, int count,
                              int frameOffset, uint32_t macroSeed, int macroSeedMode, bool routeP2) {
            if (!hasLevel) {
                lastJson = "{\"ok\":false,\"error\":\"no level loaded\"}";
                return lastJson.c_str();
            }
            if (!std::isfinite(framerate) || framerate < 1.0 || framerate > 100000.0) {
                lastJson = "{\"ok\":false,\"error\":\"invalid macro framerate\"}";
                return lastJson.c_str();
            }
            if (count < 0) {
                lastJson = "{\"ok\":false,\"error\":\"invalid input count\"}";
                return lastJson.c_str();
            }

            tps = framerate;
            world.setTps(tps);
            setupGame(startGame, world);
            seed = macroSeed;
            seedMode = std::clamp(macroSeedMode, 0, 2);
            if (seedMode != SeedNone) startGame.rng = seed;

            std::vector<ap::sim::InputEvent> jumpEvents;
            jumpEvents.reserve(static_cast<size_t>(count));
            std::vector<InputRouter::Event> routerEvents;  // every input, used with routeP2 only
            int maxFrame = 0;
            bool hasPlat = false;
            for (int i = 0; i < count; ++i) {
                int const fr = std::max(0, static_cast<int>(frames[i]));
                if (fr > maxFrame) maxFrame = fr;
                int const pl = players ? static_cast<int>(players[i]) : 1;
                int const bt = buttons ? static_cast<int>(buttons[i]) : 1;
                bool const dn = downs ? (downs[i] != 0) : false;
                if (routeP2 && bt >= 1 && bt <= 3) routerEvents.push_back({fr, bt, pl == 2, dn});
                if (bt == 1) {
                    jumpEvents.push_back(ap::sim::InputEvent{fr, dn, pl == 2});
                } else if (bt == 2 || bt == 3) {
                    hasPlat = true;
                }
            }

            // Ensure events are stably sorted by frame
            std::stable_sort(jumpEvents.begin(), jumpEvents.end(),
                             [](ap::sim::InputEvent const& a, ap::sim::InputEvent const& b) { return a.tick < b.tick; });

            std::stable_sort(routerEvents.begin(), routerEvents.end(),
                             [](InputRouter::Event const& a, InputRouter::Event const& b) { return a.tick < b.tick; });

            // Tail padding after last input so level completion / death plays out cleanly
            int const tailPad = static_cast<int>(std::ceil(tps * 3.0));
            constexpr int kMaxSimTicks = 2000000;
            int const simCap = std::min(kMaxSimTicks, std::max(static_cast<int>(std::ceil(tps * 10.0)), maxFrame + tailPad));

            // the clicks of the macro, moved by offset frames
            auto const buildPlan = [&](int offset) {
                if (routeP2) {  // the pre-pass writes it, tick by tick
                    plan.assign(static_cast<size_t>(simCap), 0);
                    return;
                }
                auto moved = jumpEvents;
                for (auto& ev : moved) ev.tick = std::max(0, ev.tick + offset);
                plan = ap::sim::routeOf(moved, simCap);
                if (static_cast<int>(plan.size()) < simCap) {
                    uint8_t const lastHeld = plan.empty() ? 0 : static_cast<uint8_t>(plan.back() & 3u);
                    plan.resize(static_cast<size_t>(simCap), lastHeld);
                }
            };

            platMove.clear();
            if (world.platformer && hasPlat) {
                platMove.assign(static_cast<size_t>(simCap), 0);
                struct PlatEv { int frame; uint8_t mask; bool down; };
                std::vector<PlatEv> pevs;
                for (int i = 0; i < count; ++i) {
                    int const bt = buttons[i];
                    if (bt != 2 && bt != 3) continue;
                    int const pl = players[i] == 2 ? 1 : 0;
                    uint8_t const bit = static_cast<uint8_t>(1u << (pl * 2 + (bt == 3 ? 1 : 0)));
                    pevs.push_back({std::max(0, static_cast<int>(frames[i])), bit, downs[i] != 0});
                }
                std::stable_sort(pevs.begin(), pevs.end(), [](PlatEv const& a, PlatEv const& b) { return a.frame < b.frame; });
                uint8_t curMask = 0;
                size_t ei = 0;
                for (int t = 0; t < simCap; ++t) {
                    while (ei < pevs.size() && pevs[ei].frame <= t) {
                        if (pevs[ei].down) curMask |= pevs[ei].mask;
                        else curMask &= static_cast<uint8_t>(~pevs[ei].mask);
                        ++ei;
                    }
                    platMove[static_cast<size_t>(t)] = curMask;
                }
            }

            // Fast pre-pass to determine exact end tick (death / complete / last input + short tail) and collect trajectory
            int endTick = 0;
            bool died = false;
            auto const prePass = [&](int offset) {
                buildPlan(offset);
                allX1.clear(); allY1.clear(); allX2.clear(); allY2.clear();
                allDual.clear(); allBtn.clear();
                clicks.clear(); swifts.clear();
                allX1.reserve(static_cast<size_t>(simCap) + 1);
                allY1.reserve(static_cast<size_t>(simCap) + 1);
                allX2.reserve(static_cast<size_t>(simCap) + 1);
                allY2.reserve(static_cast<size_t>(simCap) + 1);
                allDual.reserve(static_cast<size_t>(simCap) + 1);
                allBtn.reserve(static_cast<size_t>(simCap) + 1);

                ap::sim::Game g = startGame;
                InputRouter router;
                router.twoPlayer = world.twoPlayer;
                std::vector<InputRouter::Event> tickEvents;
                size_t nextEvent = 0;
                bool prevH1 = false, prevH2 = false;
                endTick = 0;
                for (int t = 0; t <= simCap; ++t) {
                    if (routeP2 && t < static_cast<int>(plan.size())) {
                        tickEvents.clear();
                        while (nextEvent < routerEvents.size() && std::max(0, routerEvents[nextEvent].tick + offset) <= t)
                            tickEvents.push_back(routerEvents[nextEvent++]);
                        uint8_t plat = 0;
                        plan[static_cast<size_t>(t)] = router.tick(tickEvents.data(), tickEvents.size(), g.isDualMode, plat);
                        if (!platMove.empty()) platMove[static_cast<size_t>(t)] = plat;
                    }
                    uint8_t const b = t < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(t)] : 0;
                    allX1.push_back(g.p1.x);
                    allY1.push_back(g.p1.y);
                    allX2.push_back(g.p2.x);
                    allY2.push_back(g.p2.y);
                    allDual.push_back(g.isDualMode ? 1 : 0);
                    allBtn.push_back(b);
                    endTick = t;

                    bool const h1 = (b & 1u) != 0;
                    bool const h2 = world.twoPlayer ? ((b & 2u) != 0) : h1;
                    ap::sim::SwiftSeq const* sw = ap::sim::swiftOf(b);
                    if (sw && !sw->p1.empty()) {
                        swifts.push_back({t, g.p1.x, g.p1.y, false, ap::render::detail::swiftTag(sw->p1)});
                    } else if (h1 != prevH1) {
                        clicks.push_back({t, g.p1.x, g.p1.y, h1, false});
                    }
                    if (g.isDualMode) {
                        bool const sameSpot = !world.twoPlayer && std::hypot(g.p1.x - g.p2.x, g.p1.y - g.p2.y) < 12.f;
                        std::string_view const sw2 = sw ? (world.twoPlayer ? std::string_view(sw->p2) : std::string_view(sw->p1)) : std::string_view{};
                        if (!sameSpot) {
                            if (!sw2.empty()) swifts.push_back({t, g.p2.x, g.p2.y, true, ap::render::detail::swiftTag(sw2)});
                            else if (h2 != prevH2) clicks.push_back({t, g.p2.x, g.p2.y, h2, true});
                        }
                    }
                    prevH1 = h1;
                    prevH2 = g.isDualMode ? h2 : false;

                    if (g.died || g.completed || t == simCap) break;
                    applyPlatformerInput(g, t);
                    step(g, b);
                }
                died = g.died;
            };

            // Bots do not agree on whether the first frame is 0 or 1. Without a given offset a macro that dies is also tried
            // one frame earlier and one frame later, and the offset that lasts longest is kept.
            bool const autoOffset = frameOffset == kAutoFrameOffset;
            int usedOffset = autoOffset ? 0 : std::clamp(frameOffset, -1000, 1000);
            prePass(usedOffset);
            if (autoOffset && died) {
                int bestEnd = endTick, last = 0;
                for (int const offset : {-1, 1}) {
                    prePass(offset);
                    last = offset;
                    if (!died || endTick > bestEnd) {
                        bestEnd = endTick;
                        usedOffset = offset;
                    }
                    if (!died) break;
                }
                if (last != usedOffset) prePass(usedOffset);
            }

            // Trim plan to actual run length
            if (static_cast<int>(plan.size()) > endTick + 1) plan.resize(static_cast<size_t>(endTick) + 1);
            totalTicks = endTick;
            totalSeconds = static_cast<double>(totalTicks) / tps;
            hasMacro = true;
            resetPlayback();

            char buf[200];
            std::snprintf(buf, sizeof buf, "{\"ok\":true,\"totalTicks\":%d,\"totalSeconds\":%.6f,\"dead\":%s,\"frameOffset\":%d}", totalTicks, totalSeconds,
                          died ? "true" : "false", usedOffset);
            lastJson = buf;
            return lastJson.c_str();
        }

        void setOptions(int w, int h, double pThick, double trailSec,
                        int hud, int hb, int objs, int tr, int inp, int hbTrail) {
            if (w > 0) width = std::clamp(w, 160, 3840);
            if (h > 0) height = std::clamp(h, 100, 2400);
            if (std::isfinite(pThick) && pThick >= 0.5) playerHitboxThickness = std::clamp(pThick, 0.5, 24.0);
            if (std::isfinite(trailSec)) {
                double const clamped = trailSec > 0.0 ? std::clamp(trailSec, 0.005, 5.0) : 0.0;
                if (std::fabs(clamped - trailIntervalSeconds) > 1e-6) {
                    trailIntervalSeconds = clamped;
                    trailDirty = true;
                }
            }
            if (hud >= 0) showHud = (hud != 0);
            if (hb >= 0) showHitboxes = (hb != 0);
            if (objs >= 0) showObjects = (objs != 0);
            if (tr >= 0) showTrail = (tr != 0);
            if (inp >= 0) showInputs = (inp != 0);
            if (hbTrail >= 0) {
                bool const newVal = (hbTrail != 0);
                if (newVal != hitboxTrail) {
                    hitboxTrail = newVal;
                    trailDirty = true;
                }
            }
            ensureBuffers();
        }

        int renderAt(double seconds) {
            using ap::render::Color;
            using namespace ap::render::detail;
            ensureBuffers();
            if (!hasLevel) {
                cv.resetClip();
                cv.clear({13, 15, 22, 255});
                cv.copyToRgba(rgba.data());
                return 0;
            }

            if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
            if (hasMacro && seconds > totalSeconds) seconds = totalSeconds;
            int const targetTick = hasMacro ? std::clamp(static_cast<int>(std::lround(seconds * tps)), 0, totalTicks) : 0;

            if (trailDirty || targetTick < curTick) {
                resetPlayback();
            }

            // Step simulation forward to targetTick, recording 0.05s-spaced trail stamps and 60Hz smooth camera
            bool tap1 = false, tap2 = false;
            int const camStride = std::max(1, static_cast<int>(std::lround(tps / 60.0)));
            while (curTick < targetTick && !liveGame.died && !liveGame.completed) {
                uint8_t const b = curTick < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(curTick)] : 0;
                noteInputTick(curTick, b, liveGame.isDualMode, tap1, tap2);
                applyPlatformerInput(liveGame, curTick);
                step(liveGame, b);
                ++curTick;
                recordTrailIfDue(curTick, liveGame);
                if ((curTick % camStride) == 0) updateCameraStep();
            }
            uint8_t const btnNow = (hasMacro && curTick < static_cast<int>(plan.size())) ? plan[static_cast<size_t>(curTick)] : 0;
            noteInputTick(curTick, btnNow, liveGame.isDualMode, tap1, tap2);
            if (targetTick == 0) updateCameraStep();
            curSeconds = hasMacro ? (static_cast<double>(curTick) / tps) : 0.0;

            // Compute exact layout inside width x height (keeping 16:9 gameplay inside 16:10 canvas when HUD is on!)
            int topH = 0, botH = 0, gameH = height;
            if (showHud) {
                int const ideal169 = (width * 9) / 16;
                if (height > ideal169 + 24) {
                    int const extraH = height - ideal169;
                    topH = (extraH * 65) / 100;
                    botH = extraH - topH;
                    gameH = ideal169;
                } else {
                    topH = std::min(44, std::max(26, height / 11));
                    botH = std::min(24, std::max(16, height / 22));
                    gameH = std::max(60, height - topH - botH);
                }
            }
            float const resScale = std::max(0.75f, static_cast<float>(gameH) / 720.f);
            float const baseScale = (static_cast<float>(gameH) / 340.f) * camZoom;
            float const viewWorldW = static_cast<float>(width) / baseScale;
            float const viewWorldH = static_cast<float>(gameH) / baseScale;

            cv.resetClip();
            cv.clear({13, 15, 22, 255});
            cv.setClipY(topH, topH + gameH - 1);

            View v;
            v.scale = baseScale;
            v.viewY0 = topH;
            v.viewH = gameH;
            v.w = width;
            v.h = height;
            v.x0 = liveGame.p1.x - viewWorldW * 0.30f;
            v.y1 = camY + viewWorldH * 0.50f;
            if (v.y1 - viewWorldH < -30.f) v.y1 = viewWorldH - 30.f;

            // Subtle 30-unit world grid
            float const gridStartX = std::floor(v.x0 / 30.f) * 30.f;
            for (float gx = gridStartX; gx <= v.x0 + viewWorldW + 30.f; gx += 30.f) {
                float const px = v.sx(gx);
                cv.drawLine(px, static_cast<float>(topH), px, static_cast<float>(topH + gameH - 1), {24, 29, 42, 160}, 1.f);
            }
            float const gridStartY = std::floor((v.y1 - viewWorldH) / 30.f) * 30.f;
            for (float gy = gridStartY; gy <= v.y1 + 30.f; gy += 30.f) {
                float const py = v.sy(gy);
                cv.drawLine(0.f, py, static_cast<float>(width), py, {24, 29, 42, 160}, 1.f);
            }
            float const gndY = v.sy(0.f);
            if (gndY >= topH && gndY < topH + gameH)
                cv.drawLine(0.f, gndY, static_cast<float>(width), gndY, {100, 125, 175, 220}, 2.f * resScale);

            if (liveGame.hasModeGround) {
                float const loY = v.sy(ap::sim::getMinPortalY(liveGame));
                float const hiY = v.sy(ap::sim::getMaxPortalY(liveGame));
                if (loY >= topH && loY < topH + gameH)
                    cv.drawDashedLine(0.f, loY, static_cast<float>(width), loY, {95, 165, 240, 130}, 1.2f * resScale, 8.f * resScale, 6.f * resScale);
                if (hiY >= topH && hiY < topH + gameH)
                    cv.drawDashedLine(0.f, hiY, static_cast<float>(width), hiY, {95, 165, 240, 130}, 1.2f * resScale, 8.f * resScale, 6.f * resScale);
            }

            // Live objects (moving, rotating, scaling, toggled!)
            if (showObjects) {
                float const visMinX = v.x0 - 120.f;
                float const visMaxX = v.x0 + viewWorldW + 120.f;
                for (int idx : renderObjs) {
                    ap::sim::Obj const& o = world.objs[static_cast<size_t>(idx)];
                    if (!o.movable && (o.rect.maxX() < visMinX || o.rect.x > visMaxX)) continue;
                    ObjSnap const snap = snapshotObj(liveGame, idx);
                    drawObjSnap(cv, v, snap, false, resScale);
                }
            }

            // TPS-independent hitbox trail (stamped every trailIntervalSeconds of sim time, default 0.05s!)
            if (showHitboxes && hitboxTrail && trailIntervalSeconds > 0.0) {
                float const minVisX = v.x0 - 45.f;
                float const maxVisX = v.x0 + viewWorldW + 45.f;
                for (HitboxStamp const& st : trailP1) {
                    if (st.x < minVisX || st.x > maxVisX) continue;
                    drawHitboxStampFast(cv, v, st, 150);
                }
                for (HitboxStamp const& st : trailP2) {
                    if (st.x < minVisX || st.x > maxVisX) continue;
                    drawHitboxStampFast(cv, v, st, 150);
                }
            }

            // Path centerline ribbon (recent + lookahead)
            int const backTicks = static_cast<int>(tps * 2.0);
            int const fwdTicks = static_cast<int>(tps * 2.5);
            int const tLo = std::max(0, curTick - backTicks);
            int const tHi = std::min(static_cast<int>(allX1.size()) - 1, curTick + fwdTicks);
            if (showTrail && !allX1.empty()) {
                auto drawSideTrail = [&](bool p2) {
                    Color const pastHeld = p2 ? Color{56, 238, 255, 245} : Color{46, 250, 128, 245};
                    Color const pastRel  = p2 ? Color{68, 128, 165, 185} : Color{72, 138, 108, 185};
                    Color const futHeld  = p2 ? Color{56, 232, 255, 105} : Color{46, 245, 125, 110};
                    Color const futRel   = p2 ? Color{60, 110, 145, 65}  : Color{60, 115, 90, 65};
                    float lx = 0.f, ly = 0.f;
                    bool have = false;
                    bool prevHeld = false;
                    for (int t = tLo; t <= tHi; ++t) {
                        if (p2 && !allDual[t]) { have = false; continue; }
                        float const px = v.sx(p2 ? allX2[t] : allX1[t]);
                        float const py = v.sy(p2 ? allY2[t] : allY1[t]);
                        uint8_t const b = allBtn[t];
                        bool const curHeld = (p2 && world.twoPlayer) ? ((b & 2u) != 0) : ((b & 1u) != 0);
                        if (have && (curHeld != prevHeld || std::hypot(px - lx, py - ly) >= 0.8f || t == curTick || t == tHi)) {
                            bool const isPast = (t <= curTick);
                            Color const col = isPast ? (prevHeld ? pastHeld : pastRel) : (prevHeld ? futHeld : futRel);
                            float const lw = (isPast ? (prevHeld ? 2.4f : 1.5f) : (prevHeld ? 1.5f : 1.0f)) * resScale;
                            cv.drawLine(lx, ly, px, py, col, lw);
                            lx = px; ly = py; prevHeld = curHeld;
                        } else if (!have) {
                            lx = px; ly = py; prevHeld = curHeld; have = true;
                        }
                    }
                };
                drawSideTrail(false);
                if (liveGame.isDualMode) drawSideTrail(true);
            }

            // World-space Click (▲), Release (▼), and Swift (◆ + SW:SEQ + animated pulse!) markers
            int const swiftHudPersistTicks = std::max(1, static_cast<int>(std::lround(tps * 0.25)));
            int const swiftPulseTicks = std::max(1, static_cast<int>(std::lround(tps * 0.35)));
            if (showInputs && !allX1.empty()) {
                float const mSz = std::max(0.85f, resScale * 1.05f);
                float const visMinX = v.x0 - 30.f;
                float const visMaxX = v.x0 + viewWorldW + 30.f;
                auto itC = std::lower_bound(clicks.begin(), clicks.end(), tLo,
                                            [](ClickEv const& c, int t) { return c.tick < t; });
                for (; itC != clicks.end() && itC->tick <= tHi; ++itC) {
                    if (itC->x < visMinX || itC->x > visMaxX) continue;
                    float const aScale = itC->tick <= curTick ? 0.95f : 0.45f;
                    drawClickMarker(cv, v.sx(itC->x), v.sy(itC->y), itC->press, itC->p2, mSz * 0.9f, aScale);
                }
                auto itS = std::lower_bound(swifts.begin(), swifts.end(), tLo,
                                            [](SwiftEv const& s, int t) { return s.tick < t; });
                float lastSwLabelX[2] = {-1e9f, -1e9f};
                int swStagger[2] = {0, 0};
                for (; itS != swifts.end() && itS->tick <= tHi; ++itS) {
                    if (itS->x < visMinX || itS->x > visMaxX) continue;
                    int const pIdx = itS->p2 ? 1 : 0;
                    float const sx = v.sx(itS->x);
                    float const sy = v.sy(itS->y);
                    if (sx - lastSwLabelX[pIdx] < 54.f * mSz) swStagger[pIdx] = (swStagger[pIdx] + 1) % 3;
                    else swStagger[pIdx] = 0;
                    lastSwLabelX[pIdx] = sx;
                    float const aScale = itS->tick <= curTick ? 1.f : 0.62f;
                    float pulse = -1.f;
                    if (itS->tick <= curTick && curTick - itS->tick <= swiftPulseTicks)
                        pulse = static_cast<float>(curTick - itS->tick) / static_cast<float>(swiftPulseTicks);
                    float const dir = itS->p2 ? 1.f : -1.f;
                    drawSwiftMarker(cv, sx, sy, itS->seq, itS->p2, mSz, aScale, pulse,
                                    dir * static_cast<float>(swStagger[pIdx]) * 14.f * mSz);
                }
            }

            // Live 3 player hitboxes (default 3px thickness)
            if (showHitboxes) {
                bool const sameSpot = liveGame.isDualMode && std::hypot(liveGame.p1.x - liveGame.p2.x, liveGame.p1.y - liveGame.p2.y) < 12.f;
                float const pThick = static_cast<float>(std::max(0.5, playerHitboxThickness));
                drawPlayer3Hitboxes(cv, v, liveGame.p1, sameSpot ? "P1+P2" : (liveGame.isDualMode ? "P1" : nullptr), 1.f, resScale, pThick);
                if (liveGame.isDualMode && !sameSpot)
                    drawPlayer3Hitboxes(cv, v, liveGame.p2, "P2", 1.f, resScale, pThick);
            }

            // Dedicated non-overlapping top + bottom HUD bars
            if (showHud) {
                std::string_view const sw1 = (curTick - lastSwiftTick[0] <= swiftHudPersistTicks)
                                                 ? std::string_view(lastSwiftSeq[0]) : std::string_view{};
                std::string_view const sw2 = (curTick - lastSwiftTick[1] <= swiftHudPersistTicks)
                                                 ? std::string_view(lastSwiftSeq[1]) : std::string_view{};
                drawVideoHudBars(cv, topH, topH + gameH, botH, liveGame, world, curTick, tps, btnNow, tap1, tap2, sw1, sw2,
                                 showHitboxes, showInputs, hitboxTrail && trailIntervalSeconds > 0.0, 1, trailIntervalSeconds);
            }

            cv.copyToRgba(rgba.data());
            return 1;
        }

        char const* stateJson() {
            double const progress = hasLevel ? std::clamp(static_cast<double>(liveGame.p1.x) / std::max(1.0, static_cast<double>(world.length)), 0.0, 1.0) : 0.0;
            bool const dead = hasLevel && liveGame.died;
            bool const finished = hasLevel && (liveGame.completed || (hasMacro && curTick >= totalTicks));
            char buf[320];
            std::snprintf(buf, sizeof buf,
                          "{\"time\":%.6f,\"duration\":%.6f,\"progress\":%.6f,\"dead\":%s,\"finished\":%s,"
                          "\"unsupportedObjects\":%d,\"tick\":%d,\"trailStamps\":%zu}",
                          curSeconds, totalSeconds, progress, dead ? "true" : "false", finished ? "true" : "false",
                          unsupportedObjects, curTick, trailP1.size());
            lastJson = buf;
            return lastJson.c_str();
        }
    };

}  // namespace

LP_EXPORT uintptr_t lp_create() {
    return reinterpret_cast<uintptr_t>(new PreviewSession());
}

LP_EXPORT void lp_destroy(uintptr_t handle) {
    delete reinterpret_cast<PreviewSession*>(handle);
}

LP_EXPORT char const* lp_load_level(uintptr_t handle, char const* k4Str, int k4Len, char const* metaJson, int metaLen) {
    auto* s = reinterpret_cast<PreviewSession*>(handle);
    if (!s) return "{\"ok\":false,\"error\":\"disposed\"}";
    std::string_view const k4(k4Str ? k4Str : "", k4Len > 0 ? static_cast<size_t>(k4Len) : 0);
    std::string_view const meta(metaJson ? metaJson : "", metaLen > 0 ? static_cast<size_t>(metaLen) : 0);
    return s->loadLevel(k4, meta);
}

LP_EXPORT char const* lp_load_macro(uintptr_t handle, double framerate, int32_t const* frames,
                                    uint8_t const* players, uint8_t const* buttons, uint8_t const* downs, int count,
                                    int frameOffset, uint32_t seed, int seedMode, int routeP2) {
    auto* s = reinterpret_cast<PreviewSession*>(handle);
    if (!s) return "{\"ok\":false,\"error\":\"disposed\"}";
    return s->loadMacro(framerate, frames, players, buttons, downs, count, frameOffset, seed, seedMode, routeP2 != 0);
}

LP_EXPORT void lp_set_options(uintptr_t handle, int width, int height, double playerHitboxThickness,
                              double trailIntervalSeconds, int showHud, int showHitboxes, int showObjects,
                              int showTrail, int showInputs, int hitboxTrail) {
    auto* s = reinterpret_cast<PreviewSession*>(handle);
    if (!s) return;
    s->setOptions(width, height, playerHitboxThickness, trailIntervalSeconds,
                  showHud, showHitboxes, showObjects, showTrail, showInputs, hitboxTrail);
}

LP_EXPORT int lp_render_at(uintptr_t handle, double seconds) {
    auto* s = reinterpret_cast<PreviewSession*>(handle);
    if (!s) return 0;
    return s->renderAt(seconds);
}

LP_EXPORT uint8_t const* lp_frame_ptr(uintptr_t handle) {
    auto* s = reinterpret_cast<PreviewSession*>(handle);
    if (!s || s->rgba.empty()) return nullptr;
    return s->rgba.data();
}

LP_EXPORT int lp_frame_size(uintptr_t handle) {
    auto* s = reinterpret_cast<PreviewSession*>(handle);
    if (!s) return 0;
    return static_cast<int>(s->rgba.size());
}

LP_EXPORT char const* lp_state_json(uintptr_t handle) {
    auto* s = reinterpret_cast<PreviewSession*>(handle);
    if (!s) return "{\"time\":0,\"duration\":0,\"progress\":0,\"dead\":false,\"finished\":false,\"unsupportedObjects\":0}";
    return s->stateJson();
}
