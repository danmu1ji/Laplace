// apsim: command line build of the simulator, to check it against recordings (verify), search a level outside
// the game (solve) and run the self tests (test, exit code 1 when a check fails) and the other debug commands.
// Build: g++ -std=c++20 -O2 -pthread -o apsim tools/apsim.cpp sim/*.cpp

#include <map>
#include <set>
#include <algorithm>
#include <array>
#include "../sim/gd.hpp"
#include "../sim/jsonl.hpp"
#include "../sim/recording.hpp"
#include "../sim/search.hpp"
#include "../sim/search_internal.hpp"
#include "../sim/robust.hpp"
#include "../sim/swift.hpp"
#include "../sim/campaign.hpp"
#include "render.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <climits>
#include <random>
#include <string>

using namespace ap::sim;

namespace ap::sim::trigger_impl {
    void controlCommands(Game& g, int uid, int control, int cmd);
    void controlTriggersInGroup(Game& g, int group, int cmd);
}

namespace {
    // reads a comma separated list of integers from an environment variable
    std::vector<int> intListEnv(char const* name) {
        std::vector<int> out;
        if (char const* e = std::getenv(name))
            for (char const* q = e; *q;) {
                out.push_back(std::atoi(q));
                while (*q && *q != ',') ++q;
                if (*q == ',') ++q;
            }
        return out;
    }

    // gamemode letter, same letters as the recordings (RecRow::mode)
    char modeChar(Player const& p) {
        if (p.isShip) return 'S';
        if (p.isBall) return 'B';
        if (p.isBird) return 'U';
        if (p.isDart) return 'W';
        if (p.isRobot) return 'R';
        if (p.isSpider) return 'P';
        if (p.isSwing) return 'G';
        return 'C';
    }

    // true if the flag is among the arguments
    // route of a text macro file (see parseRoute), its first line only unless `whole`
    std::vector<uint8_t> readRoute(std::string const& path, bool whole = false) {
        std::ifstream file(path);
        std::string text;
        if (whole)
            text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        else
            std::getline(file, text);
        return parseRoute(text);
    }

    // GDR inputs: a swift is several entries on one frame, in order
    std::string gdrInputs(std::vector<uint8_t> const& route) {
        std::string out = "[";
        for (InputEvent const& e : routeEvents(route)) {
            if (out.size() > 1) out += ',';
            out += "{\"frame\":" + std::to_string(e.tick) + ",\"btn\":1,\"2p\":" + (e.p2 ? "true" : "false") +
                   ",\"down\":" + (e.down ? "true" : "false") + "}";
        }
        return out + "]";
    }

    std::vector<uint8_t> routeOfGdr(ap::jsonl::Value const* arr, int ticks) {
        std::vector<InputEvent> events;
        if (arr && arr->kind == ap::jsonl::Value::Array)
            for (auto const& e : arr->arr) {
                if (e.kind != ap::jsonl::Value::Object || e.intOr("btn", 1) != 1) continue;
                events.push_back({std::max(0, e.intOr("frame", 0)), e.boolOr("down", false), e.boolOr("2p", false)});
            }
        std::stable_sort(events.begin(), events.end(), [](InputEvent const& a, InputEvent const& b) { return a.tick < b.tick; });
        int lost = 0;
        std::vector<uint8_t> route = routeOf(events, ticks, &lost);
        if (lost > 0) std::fprintf(stderr, "macro : %d swift(s) lost, the table is full\n", lost);
        return route;
    }

    bool hasFlag(int argc, char** argv, char const* flag) {
        for (int i = 2; i < argc; ++i)
            if (!std::strcmp(argv[i], flag)) return true;
        return false;
    }

    // --seed N and --seed-mode tick|reset of the commands that play a macro. False when one is wrong: says why.
    bool parseMacroSeed(int argc, char** argv, ap::render::MacroSeed& out) {
        using Seed = ap::render::MacroSeed;
        bool hasSeed = false;
        bool hasMode = false;
        Seed::Mode mode = Seed::EveryTick;
        for (int i = 2; i < argc; ++i) {
            bool const isSeed = !std::strcmp(argv[i], "--seed");
            if (!isSeed && std::strcmp(argv[i], "--seed-mode")) continue;
            char const* const text = i + 1 < argc ? argv[++i] : "";
            if (isSeed) {
                uint64_t value = 0;
                bool ok = *text != 0;
                for (char const* c = text; ok && *c; ++c) {
                    ok = *c >= '0' && *c <= '9';
                    if (ok) value = value * 10 + static_cast<uint64_t>(*c - '0');
                    if (value > 0xffffffffull) ok = false;
                }
                if (!ok) {
                    std::fprintf(stderr, "--seed : \"%s\" is not a whole number from 0 to 4294967295\n", text);
                    return false;
                }
                out.value = static_cast<uint32_t>(value);
                hasSeed = true;
            } else {
                hasMode = true;
                if (!std::strcmp(text, "tick")) mode = Seed::EveryTick;
                else if (!std::strcmp(text, "reset")) mode = Seed::OnReset;
                else {
                    std::fprintf(stderr, "--seed-mode : \"%s\" is not tick or reset\n", text);
                    return false;
                }
            }
        }
        if (hasMode && !hasSeed) {
            std::fprintf(stderr, "--seed-mode needs --seed N\n");
            return false;
        }
        if (hasSeed) out.mode = mode;
        return true;
    }

    // fresh game on a loaded level, copies the level settings then resets
    void setupGame(Game& g, World const& w) {
        g.world = &w;
        g.twoPlayerMode = w.twoPlayer;
        g.disableCameraGridSnap = w.gridSnapOff;
        g.enable22Changes = w.enable22;
        g.startX = w.startX;
        g.startY = w.startY;
        if (char const* seed = debugOptions().seed) g.rngSeed = static_cast<uint32_t>(std::strtoul(seed, nullptr, 0));
        g.reset();
    }

    // frames like when the mod plays, legacyCadence > 0 uses the old fixed frames of that many steps
    void applyModFrames(World& w, int legacyCadence) {
        if (w.startLastMaxPortalY < 0.f) w.startLastMaxPortalY = 0.f;
        w.camUnk322a = false;
        if (legacyCadence > 0) {
            w.modPlays = true;
            w.allVisible = false;
            w.frameCadence = legacyCadence;
            return;
        }
        w.useModFrames(kModCadence);
    }

    // copies a recorded row into the player, full = almost every field, otherwise only position/speed/button/time
    void applyRow(Player& p, RecRow const& row, bool full) {
        p.x = row.nx;
        p.y = row.ny;
        p.yVelocity = row.yv;
        p.holdingJump = row.held;
        p.totalTime = row.tt;
        if (!full) return;
        p.lastX = row.nx;
        p.lastY = row.ny;
        p.playerSpeed = row.xs;
        p.speedMultiplier = row.sm;
        p.gravity = row.g;
        p.yStart = row.ys;
        p.gravityMod = row.gm;
        p.vehicleSize = row.vs;
        p.spriteWidthScale = row.vs;
        p.spriteHeightScale = row.vs;
        p.isShip = row.mode == 'S';
        p.isBall = row.mode == 'B';
        p.isBird = row.mode == 'U';
        p.isDart = row.mode == 'W';
        p.isRobot = row.mode == 'R';
        p.isSpider = row.mode == 'P';
        p.isSwing = row.mode == 'G';
        p.isOnGround = row.flag(RecRow::OnGround);
        p.isOnGround2 = row.flag(RecRow::OnGround2);
        p.isOnGround3 = row.flag(RecRow::OnGround3);
        p.isOnGround4 = row.flag(RecRow::OnGround4);
        p.isOnSlope = row.flag(RecRow::OnSlope);
        p.wasOnSlope = row.flag(RecRow::WasOnSlope);
        p.isUpsideDown = row.flag(RecRow::UpsideDown);
        p.isDashing = row.flag(RecRow::Dashing);
        p.isAccelerating = row.flag(RecRow::Accelerating);
        p.jumpBuffered = row.flag(RecRow::JumpBuffered);
        p.stateRingJump = row.flag(RecRow::StateRingJump);
        p.stateJumpBuffered = row.flag(RecRow::StateJumpBuffered) ? 1 : 0;
        p.wasJumpBuffered = row.flag(RecRow::WasJumpBuffered);
        p.touchedRing = row.flag(RecRow::TouchedRing);
        p.touchedPad = row.flag(RecRow::TouchedPad);
        p.maybeIsBoosted = row.flag(RecRow::MaybeBoosted);
        p.isLocked = row.flag(RecRow::Locked);
        p.isSliding = row.flag(RecRow::Sliding);
        p.isDead = row.flag(RecRow::Dead);
        p.ringJumpRelated = row.flag(RecRow::RingJumpRelated);
        p.hasEverJumped = row.flag(RecRow::HasEverJumped);
        p.isGoingLeft = row.flag(RecRow::GoingLeft);
        p.isSideways = row.flag(RecRow::Sideways);
        p.wasRobotJump = row.flag(RecRow::WasRobotJump);
        p.touchedCustomRing = row.flag(RecRow::TouchedCustomRing);
        p.touchedGravityPortal = row.flag(RecRow::TouchedGravityPortal);
        p.isCollidingWithSlope = row.flag(RecRow::CollidingWithSlope);
        p.stateRingJump2 = row.flag(RecRow::StateRingJump2);
        p.padRingRelated = row.flag(RecRow::PadRingRelated);
        p.maybeIsFalling = row.flag(RecRow::MaybeFalling);
        p.isCurrentSlopeTop = row.flag(RecRow::CurrentSlopeTop);
        p.hasEverHitRing = row.flag(RecRow::HasEverHitRing);
        p.lastJumpTime = row.ljt;
        p.lastLandTime = row.llt;
        p.lastFlipTime = row.lft;
        p.slopeAngle = row.sa;
        p.slopeVelocity = row.sv;
        p.slopeAngleRadians = row.sar;
        p.currentSlope = row.csl;
        p.lastGroundObject = row.lgo;
        p.collidedObject = row.col;
        p.objectSnappedTo = row.ost;
        p.lastActivatedPortal = row.lap;
        p.snapDistance = row.snap;
        p.fallSpeed = row.fs;
        p.yVelocityBeforeSlope = row.yvbs;
        p.collidedTopMinY = row.ctmy;
        p.collidedBottomMaxY = row.cbmy;
        p.collidedLeftMaxX = row.clmx;
        p.collidedRightMinX = row.crmx;
        p.groundYVelocity = row.gyv;
        p.currentSlopeYVelocity = row.csyv;
        p.hitboxSize = row.hb;
        p.width = row.pw;
        p.height = row.ph;
        p.rotationSpeed = row.rs;
        p.accelerationOrSpeed = row.aos;
        p.fallStartY = row.fsy;
        p.lastPortalX = row.lpx;
        p.lastPortalY = row.lpy;
        p.stateOnGround = row.so;
        p.stateNoAutoJump = row.sna;
        p.stateHitHead = row.shh;
        p.stateFlipGravity = row.sfg;
        p.stateDartSlide = row.sds;
        p.lastCollisionBottom = row.ucol[0];
        p.lastCollisionTop = row.ucol[1];
        p.lastCollisionLeft = row.ucol[2];
        p.lastCollisionRight = row.ucol[3];
        p.unk50C = row.unk[0];
        p.unk510 = row.unk[1];
        p.rotation = row.rot;
        p.touchingRings.clear();
    }

    struct Diff {
        std::string what;
        double sim = 0;
        double real = 0;
        bool cosmetic = false;
    };

    // compares the sim player with the next recorded row, returns true if there is no hard difference
    bool compareRow(Player const& p, RecRow const& row, std::vector<Diff>& diffs, double tolPos, double tolVel) {
        auto num = [&](char const* what, double a, double b, double tol) {
            if (std::fabs(a - b) > tol) diffs.push_back({what, a, b, false});
        };
        auto soft = [&](char const* what, double a, double b, double tol) {
            if (std::fabs(a - b) > tol) diffs.push_back({what, a, b, true});
        };
        auto flag = [&](char const* what, bool a, bool b) {
            if (a != b) diffs.push_back({what, a ? 1.0 : 0.0, b ? 1.0 : 0.0});
        };
        num("x", p.x, row.nx, tolPos);
        num("y", p.y, row.ny, tolPos);
        num("yVelocity", p.yVelocity, row.yv, tolVel);
        num("playerSpeed", p.playerSpeed, row.xs, 1e-6);
        num("vehicleSize", p.vehicleSize, row.vs, 1e-6);
        num("gravityMod", p.gravityMod, row.gm, 1e-6);
        num("totalTime", p.totalTime, row.tt, 1e-4);
        if (modeChar(p) != row.mode) diffs.push_back({std::string("mode ") + modeChar(p) + " vs " + row.mode, 0, 0});
        flag("isOnGround", p.isOnGround, row.flag(RecRow::OnGround));
        flag("isOnGround2", p.isOnGround2, row.flag(RecRow::OnGround2));
        flag("isOnGround3", p.isOnGround3, row.flag(RecRow::OnGround3));
        flag("isUpsideDown", p.isUpsideDown, row.flag(RecRow::UpsideDown));
        flag("isDashing", p.isDashing, row.flag(RecRow::Dashing));
        flag("isAccelerating", p.isAccelerating, row.flag(RecRow::Accelerating));
        flag("jumpBuffered", p.jumpBuffered, row.flag(RecRow::JumpBuffered));
        flag("stateRingJump", p.stateRingJump, row.flag(RecRow::StateRingJump));
        flag("touchedPad", p.touchedPad, row.flag(RecRow::TouchedPad));
        flag("maybeIsBoosted", p.maybeIsBoosted, row.flag(RecRow::MaybeBoosted));
        flag("isOnSlope", p.isOnSlope, row.flag(RecRow::OnSlope));
        flag("wasOnSlope", p.wasOnSlope, row.flag(RecRow::WasOnSlope));
        flag("padRingRelated", p.padRingRelated, row.flag(RecRow::PadRingRelated));
        flag("maybeIsFalling", p.maybeIsFalling, row.flag(RecRow::MaybeFalling));
        flag("isCollidingWithSlope", p.isCollidingWithSlope, row.flag(RecRow::CollidingWithSlope));
        num("collidedTopMinY", p.collidedTopMinY, row.ctmy, 1e-3);
        num("collidedBottomMaxY", p.collidedBottomMaxY, row.cbmy, 1e-3);
        num("lastGroundObject", p.lastGroundObject, row.lgo, 0);
        soft("lastActivatedPortal", p.lastActivatedPortal, row.lap, 0);
        num("objectSnappedTo", p.objectSnappedTo, row.ost, 0);
        soft("snapDistance", p.snapDistance, row.snap, 1e-3);
        soft("fallSpeed", p.fallSpeed, row.fs, tolVel);
        num("hitboxSize", p.hitboxSize, row.hb, 1e-6);
        num("width", p.width, row.pw, 1e-6);
        num("accelerationOrSpeed", p.accelerationOrSpeed, row.aos, 1e-6);
        num("fallStartY", p.fallStartY, row.fsy, tolPos);
        num("stateOnGround", p.stateOnGround, row.so, 0);
        num("stateNoAutoJump", p.stateNoAutoJump, row.sna, 0);
        num("stateHitHead", p.stateHitHead, row.shh, 0);
        num("stateFlipGravity", p.stateFlipGravity, row.sfg, 0);
        num("unk50C", p.unk50C, row.unk[0], 0);
        num("unk510", p.unk510, row.unk[1], 0);
        num("touchingRings", static_cast<double>(p.touchingRings.size()), row.ta, 0);
        soft("rotation", p.rotation, row.rot, 0.5);
        bool hard = false;
        for (auto const& d : diffs) hard = hard || !d.cosmetic;
        return !hard;
    }

    // builds the camera track and moving objects timeline from a recording, attaches it if not empty
    bool timelineFromRecording(Recording const& rec, World& w, Timeline& tl, int tlOffset) {
        for (auto const& row : rec.rows) {
            if (row.p != 1 || row.cz <= 0.f) continue;
            CamKey k;
            k.tick = row.t;
            k.zoom = row.cz;
            k.offsetY = row.coy;
            k.timeWarp = row.tw;
            k.zoomChanging = row.zc;
            k.staticMode = row.cs;
            k.minPortalY = row.pmin;
            k.maxPortalY = row.pmax;
            if (!tl.cam.empty()) {
                auto const& last = tl.cam.back();
                if (last.zoom == k.zoom && last.offsetY == k.offsetY && last.timeWarp == k.timeWarp &&
                    last.zoomChanging == k.zoomChanging && last.staticMode == k.staticMode &&
                    last.minPortalY == k.minPortalY && last.maxPortalY == k.maxPortalY)
                    continue;
            }
            tl.cam.push_back(k);
        }
        for (auto const& row : rec.rows)
            if (row.p == 1) tl.xTicks.emplace_back(row.t, row.nx);
        if (rec.objEvents.empty() && tl.cam.empty()) return false;
        tl.build(rec.objEvents, w);
        tl.tickOffset = tlOffset;
        w.attach(&tl);
        std::printf("timeline : %zu moving objects, %zu events, ticks %d..%d (offset %d) ; camera track : %zu keys\n",
                    tl.objs.size(), rec.objEvents.size(), tl.firstTick, tl.lastTick, tl.tickOffset, tl.cam.size());
        return true;
    }

    // prints what the sim can do with the triggers of this level
    void printTriggerStatus(World const& w) {
        if (!w.hasTriggerData) {
            std::printf("triggers : no data in the export (recorded timeline only)\n");
            return;
        }
        size_t triggerCount = 0;
        size_t positionalCount = 0;
        for (auto const& o : w.objs)
            if (o.cls == 1 && o.trigger) ++triggerCount;
        for (auto const& e : w.spawnLists) positionalCount += e.second.size();
        std::printf("triggers : simulated (%zu triggers, %zu positional, %d groups, %zu dynamic blocks)\n",
                    triggerCount, positionalCount, w.maxGroup, w.dynamicBlocks.size());
        if (!w.kfOptGroups.empty()) {
            size_t optimizedCount = 0;
            for (auto const& o : w.objs)
                if (o.kfOpt) ++optimizedCount;
            std::printf("optimized moving keyframes : %zu in %zu groups (moved at the end of the frame)\n",
                        optimizedCount, w.kfOptGroups.size());
        }
        if (!w.unsupported.empty()) {
            std::printf("not supported (ignored) :");
            for (auto const& u : w.unsupported) std::printf(" %s", u.c_str());
            std::printf("\n");
        }
        if (!w.cameraUnsupported.empty()) {
            std::printf("camera : not simulated (");
            for (auto const& u : w.cameraUnsupported) std::printf(" %s", u.c_str());
            std::printf(" ) : flying mode limits taken from the recorded camera track\n");
        }
        if (!w.approximations.empty()) {
            std::printf("approximations :");
            for (auto const& u : w.approximations) std::printf(" %s", u.c_str());
            std::printf("\n");
        }
    }

    struct ObjCmp {
        int ticksWithDiff = 0;
        int shown = 0;
        int maxShown = 12;
        int firstTick = -1;
        int watchUid = -1;
        float win = 0;
        struct Per {
            int first = -1;
            int last = -1;
            int n = 0;
            float maxD = 0;
            float maxR = 0;
            bool dis = false;
        };
        std::map<int, Per> per;
    };

    // compares each simulated moving object with its recorded state at this tick, updates cmp
    void compareObjects(Game& g, Timeline const& tl, int tick, ObjCmp& cmp) {
        if (!g.trig.on || tl.objs.empty()) return;
        if (cmp.watchUid >= 0) {
            GObj watched = g.objByUid(cmp.watchUid);
            if (watched && (tick % 10) == 0) {
                Point const p = watched.getRealPosition();
                Rect const r = watched.getObjectRect();
                std::printf(
                        "  [sim track] uid %d tick %d : (%.4f, %.4f) rot %.2f rect [%.2f %.2f %.2f %.2f] player (%.1f, "
                        "%.1f)\n",
                        cmp.watchUid, tick, p.x, p.y, watched.rotation(), r.x, r.y, r.w, r.h, g.p1.x, g.p1.y);
            }
        }
        int diffCount = 0;
        for (size_t d = 0; d < tl.objs.size(); ++d) {
            TimelineKey const& key = tl.at(static_cast<int>(d), tick - tl.tickOffset);
            if (key.tick == INT_MIN && tick - tl.tickOffset + tl.tickOffset < tl.firstTick) {}
            GObj o = g.obj(tl.objs[d].objIndex);
            Point const p = o.getRealPosition();
            if (p.x < g.p1.x - 1100.f && static_cast<float>(o.o->posX) < g.p1.x - 1100.f) continue;
            if (cmp.win > 0.f &&
                (std::fabs(key.x - g.p1.x) > cmp.win - 100.f || std::fabs(key.y - g.p1.y) > cmp.win - 100.f ||
                 std::fabs(p.x - g.p1.x) > cmp.win - 100.f || std::fabs(p.y - g.p1.y) > cmp.win - 100.f))
                continue;
            bool const simOff = o.disabled() || o.st().destroyed;
            bool const realOff = (key.flags & 3u) != 0;
            float const rot = o.rotation();
            bool diff = std::fabs(p.x - key.x) > 1e-3f || std::fabs(p.y - key.y) > 1e-3f || simOff != realOff ||
                        std::fabs(rot - key.rot) > 1e-2f;
            if (o.uid() == cmp.watchUid)
                std::printf(
                        "  [track] uid %d tick %d : sim (%.4f, %.4f) rot %.2f %s ; real (%.4f, %.4f) rot %.2f %s%s\n",
                        o.uid(), tick, p.x, p.y, rot, simOff ? "off" : "on", key.x, key.y, key.rot,
                        realOff ? "off" : "on", diff ? " MISMATCH" : "");
            if (!diff) continue;
            ++diffCount;
            {
                auto& stats = cmp.per[o.uid()];
                if (stats.first < 0) stats.first = tick;
                stats.last = tick;
                ++stats.n;
                stats.maxD = std::max(stats.maxD, std::max(std::fabs(p.x - key.x), std::fabs(p.y - key.y)));
                stats.maxR = std::max(stats.maxR, std::fabs(rot - key.rot));
                if (simOff != realOff) stats.dis = true;
            }
            if (cmp.shown < 12) {
                std::printf(
                        "  object uid %d (id %d) tick %d : sim (%.4f, %.4f) rot %.2f %s ; real (%.4f, %.4f) rot %.2f "
                        "%s\n",
                        o.uid(), o.o->id, tick, p.x, p.y, rot, simOff ? "off" : "on", key.x, key.y, key.rot,
                        realOff ? "off" : "on");
                ++cmp.shown;
            }
        }
        if (diffCount) {
            ++cmp.ticksWithDiff;
            if (cmp.firstTick < 0) cmp.firstTick = tick;
        }
    }

    void applyEnvContext(World& w);

    // "apsim info": trigger status and histogram of 2.2 / unsupported triggers
    int cmdInfo(int argc, char** argv) {
        if (argc < 3) {
            std::fprintf(stderr, "usage: apsim info <level.objects.jsonl>\n");
            return 2;
        }
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        std::printf("level : %zu objects, length %.1f, enable22 %d, platformer %d\n", w.objs.size(), w.length,
                    w.enable22 ? 1 : 0, w.platformer ? 1 : 0);
        printTriggerStatus(w);
        std::map<int, int> countById;
        for (auto const& o : w.objs)
            if (o.cls == 1 && (o.id >= 1900 || unsupportedReason(w, o))) ++countById[o.id];
        std::printf("triggers (id >= 1900 or not supported) :");
        for (auto const& [id, n] : countById)
            std::printf(" %d×%d%s", id, n, [&] {
                for (auto const& o : w.objs)
                    if (o.id == id && o.cls == 1) return unsupportedReason(w, o) ? "!" : "";
                return "";
            }());
        std::printf("\n");
        return 0;
    }

    // reads APSIM_ATTEMPTS and APSIM_PITEMS=item:value,... into the level
    void applyEnvContext(World& w) {
        if (debugOptions().attempts >= 0) {
            w.attempts = debugOptions().attempts;
            std::printf("game attempt (APSIM_ATTEMPTS) : %d\n", w.attempts);
        }
        char const* e = debugOptions().persistentItems;
        if (!e) return;
        std::string str(e);
        size_t start = 0;
        while (start < str.size()) {
            size_t end = str.find(',', start);
            if (end == std::string::npos) end = str.size();
            std::string const pair = str.substr(start, end - start);
            size_t const colon = pair.find(':');
            if (colon != std::string::npos)
                w.persistentItems.emplace_back(std::atoi(pair.substr(0, colon).c_str()),
                                               std::atoi(pair.substr(colon + 1).c_str()));
            start = end + 1;
        }
        std::sort(w.persistentItems.begin(), w.persistentItems.end());
        std::printf("persistent items (APSIM_PITEMS) :");
        for (auto const& p : w.persistentItems) std::printf(" %d=%d", p.first, p.second);
        std::printf("\n");
    }

    // attempt context from a recording (game attempts, teleport rng, persistent items)
    void applyAttemptContext(Recording const& rec, World& w) {
        if (rec.gameAttempts >= 0) w.attempts = rec.gameAttempts;
        w.camUnk322a = rec.unk322a >= 0 ? rec.unk322a != 0 : (rec.attempt == 1 && rec.modPlays == 0);
        if (rec.hasTpRng) {
            w.tpRngKnown = true;
            w.tpRngSeed = rec.tpRng;
        }
        if (rec.hasPersist) {
            w.persistentItems = rec.persistentItems;
            w.persistentTimers.clear();
            for (int k : rec.persistentTimers) w.persistentTimers.emplace_back(k, 0.0);
            bool any = false;
            for (auto const& e : rec.persistentItems)
                if (e.second != 0) any = true;
            if (any) {
                std::printf("persistent items :");
                for (auto const& e : rec.persistentItems) std::printf(" %d=%d", e.first, e.second);
                std::printf("\n");
            }
        }
    }

    // game frames of the recording, used to place the optimized keyframes
    void applyFrames(Recording const& rec, World& w) {
        w.frameStarts = recordingFrameStarts(rec);
        if (w.kfOptGroups.empty()) return;
        bool hasLt = false;
        for (auto const& row : rec.rows) {
            if (row.lt) {
                hasLt = true;
                break;
            }
        }
        if (w.frameStarts.empty())
            std::printf("frames : unknown (optimized keyframes kept up to date every step)\n");
        else
            std::printf("frames : %zu (%s), %.2f steps on average ; optimized keyframes in %zu groups\n",
                        w.frameStarts.size(), hasLt ? "recorded" : "deduced from m_position",
                        static_cast<double>(rec.rows.size()) / static_cast<double>(w.frameStarts.size()),
                        w.kfOptGroups.size());
    }

    // "apsim verify": replays a recording tick by tick and compares the sim with the real game, 0 if identical
    int cmdVerify(int argc, char** argv) {
        if (argc < 4) {
            std::fprintf(stderr,
                         "usage: apsim verify <level.objects.jsonl> <recording.jsonl> [--max N] [--verbose] "
                         "[--continue] [--notrig] [--noclip] [--mod|--nomod]\n");
            return 2;
        }
        int maxDiffs = 10;
        int traceTick = -1;
        int traceEnd = -1;
        int tlOffset = 1;
        int watchUid = -1;
        int untilTick = INT_MAX;
        bool rngFree = false;
        bool spawnsFirst = true;
        bool verbose = false;
        bool keepGoing = false;
        double tpsArg = -1.0;
        for (int i = 4; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--max") && i + 1 < argc)
                maxDiffs = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--verbose"))
                verbose = true;
            else if (!std::strcmp(argv[i], "--continue"))
                keepGoing = true;
            else if (!std::strcmp(argv[i], "--trace") && i + 1 < argc) {
                char const* arg = argv[++i];
                traceTick = std::atoi(arg);
                char const* dash = std::strchr(arg + 1, '-');
                traceEnd = dash ? std::atoi(dash + 1) : traceTick;
            } else if (!std::strcmp(argv[i], "--tloff") && i + 1 < argc)
                tlOffset = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--obj") && i + 1 < argc)
                watchUid = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--until") && i + 1 < argc)
                untilTick = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--tps") && i + 1 < argc)
                tpsArg = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--rngfree"))
                rngFree = true;
            else if (!std::strcmp(argv[i], "--spawnsfirst"))
                spawnsFirst = true;
            else if (!std::strcmp(argv[i], "--nospawnsfirst"))
                spawnsFirst = false;
        }
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        bool noTrig = false;
        bool noclip = false;
        int modFrames = -1;
        for (int i = 4; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--notrig")) noTrig = true;
            if (!std::strcmp(argv[i], "--noclip")) noclip = true;
            if (!std::strcmp(argv[i], "--mod")) modFrames = 1;
            if (!std::strcmp(argv[i], "--nomod")) modFrames = 0;
        }
        if (noTrig) {
            w.hasTriggerData = false;
            w.build();
        }
        printTriggerStatus(w);
        Recording rec;
        if (!loadRecording(argv[3], rec, &err)) {
            std::fprintf(stderr, "recording : %s\n", err.c_str());
            return 1;
        }
        std::printf("level %s : %zu objects, length %.1f ; recording : %zu ticks, end \"%s\"\n", w.levelName.c_str(),
                    w.objs.size(), w.length, rec.rows.size(), rec.endWhy.c_str());
        if (rec.rows.empty()) return 1;
        applyAttemptContext(rec, w);
        if (modFrames < 0) modFrames = rec.modPlays == 2 ? 1 : 0;
        if (rec.modPlays >= 1)
            std::printf("recording made while the mod was playing%s\n",
                        rec.modPlays == 2 ? " (one step per game update)" : "");
        if (modFrames == 1) {
            w.useModFrames(kModCadence);
            std::printf("frames : the mod's (every step is a frame, first frame of %d steps)\n", kModCadence);
        } else {
            applyFrames(rec, w);
        }
        double const useTps = (tpsArg > 0.0) ? tpsArg : (rec.tps > 0.0 ? rec.tps : 240.0);
        w.setTps(useTps);
        if (w.tps != 240.0)
            std::printf("tps : %.4f (%s)\n", w.tps, tpsArg > 0.0 ? "override" : "recording");
        if (w.startLastMaxPortalY < 0.f) w.startLastMaxPortalY = 0.f;
        Timeline tl;
        timelineFromRecording(rec, w, tl, tlOffset);
        Game g;
        setupGame(g, w);

        uint32_t seed = 0;
        bool haveSeed = false;
        if (rec.hasRngSeed) {
            seed = rec.rngSeed;
            haveSeed = true;
        } else if (rec.hasRng) {
            seed = rec.rng;
            for (int k = g.resetDraws(); k > 0; --k) seed = Game::rngPrev(seed);
            haveSeed = true;
        }
        if (haveSeed && rec.rows[0].t == 0) {
            g.rngSeed = seed;
            g.reset();
        }
        rec.p2l.apply(g.p2);
        if (rec.hasRng && rec.rows[0].t > 0) g.rng = rec.rng;
        g.noclip = noclip;
        if (noclip)
            std::printf(
                    "noclip : the recording was made with a noclip mod (death without effect) ; the simulator does the "
                    "same\n");
        ObjCmp objCmp;
        objCmp.watchUid = watchUid;
        objCmp.win = rec.objWin;
        if (g.trig.on)
            std::printf("objects : simulated positions compared to the recorded timeline (%zu moving objects)\n",
                        tl.objs.size());

        bool const replayPre = rec.rows[0].t > 0 && !rec.preInputs.empty() && rec.preInputs[0].first == 0;
        if (replayPre) {
            int const firstTick = rec.rows[0].t;
            auto heldAt = [&](int t) -> uint8_t {
                if (t >= firstTick) {
                    uint8_t buttons = rec.rows[0].pressed() ? 1 : 0;
                    for (auto const& row2 : rec.rows2)
                        if (row2.t == firstTick && row2.pressed() && w.twoPlayer) buttons |= 2;
                    return buttons;
                }
                auto it = std::upper_bound(rec.preInputs.begin(), rec.preInputs.end(), t,
                                           [](int v, auto const& e) { return v < e.first; });
                return it == rec.preInputs.begin() ? 0 : std::prev(it)->second;
            };
            auto run = [&](Game& game, bool ignore) {
                setupGame(game, w);
                if (haveSeed) {
                    game.rngSeed = seed;
                    game.reset();
                }
                rec.p2l.apply(game.p2);
                game.noclip = noclip;
                game.ignoreDamage = ignore;
                while (game.tick < firstTick && !game.playerDied) stepTick(game, heldAt(game.tick + 1));
            };
            run(g, false);
            if (g.playerDied) {
                std::printf(
                        "(replay from tick 0 : the simulator dies at tick %d (object uid %d) before the recording "
                        "starts - earlier divergence ; replayed without death)\n",
                        g.tick, g.killerUid);
                run(g, true);
                g.ignoreDamage = false;
            }
            if (rec.hasRng && g.rng != rec.rng) {
                std::printf(
                        "(replay from tick 0 : different rng at tick %d - sim %u, real %u ; the real one is used)\n",
                        firstTick, static_cast<unsigned>(g.rng), static_cast<unsigned>(rec.rng));
                g.rng = rec.rng;
            }
            std::printf("(recording started at tick %d : attempt replayed from tick 0 with its %zu input change(s))\n",
                        firstTick, rec.preInputs.size());
            {
                std::vector<Diff> preDiffs;
                compareRow(g.p1, rec.rows[0], preDiffs, 1e-4, 1e-9);
                preDiffs.erase(std::remove_if(preDiffs.begin(), preDiffs.end(),
                                              [](Diff const& d) { return d.what == "totalTime"; }),
                               preDiffs.end());
                if (!preDiffs.empty()) {
                    std::printf("resync : %zu difference(s) at tick %d :\n", preDiffs.size(), firstTick);
                    for (auto const& d : preDiffs)
                        std::printf("    %-22s sim=%.6f real=%.6f\n", d.what.c_str(), d.sim, d.real);
                }
            }
        } else if (g.trig.on && rec.rows[0].t > 0) {
            Game fastForward;
            setupGame(fastForward, w);
            if (haveSeed) {
                fastForward.rngSeed = seed;
                fastForward.reset();
            }
            rec.p2l.apply(fastForward.p2);
            fastForward.ignoreDamage = true;
            fastForward.noclip = noclip;
            while (fastForward.tick < rec.rows[0].t) stepTick(fastForward, false);
            auto savedObjState = g.objState;
            g = fastForward;
            g.ignoreDamage = false;
            g.noclip = noclip;
            g.objState = savedObjState;
            for (auto const& e : fastForward.objState.items)
                if (isSpawnableTrigger(w.objs[static_cast<size_t>(e.first)].id)) g.objState[e.first] = e.second;
            if (rec.hasRng) g.rng = rec.rng;
            std::printf("(recording started at tick %d : triggers advanced without inputs until then)\n",
                        rec.rows[0].t);
        }
        RecRow const& firstRow = rec.rows[0];
        if (firstRow.t == 0) {
            std::vector<Diff> startDiffs;
            compareRow(g.p1, firstRow, startDiffs, 1e-4, 1e-9);
            if (!startDiffs.empty()) {
                std::printf("simulated start differs from the real start : %zu difference(s) :\n", startDiffs.size());
                for (auto const& d : startDiffs)
                    std::printf("    %-22s sim=%.6f real=%.6f\n", d.what.c_str(), d.sim, d.real);
            }
        }
        {
            float const lastDx = g.p1.x - g.p1.lastX;
            float const lastDy = g.p1.y - g.p1.lastY;
            applyRow(g.p1, firstRow, true);
            if (firstRow.t > 0) {
                g.p1.lastX = g.p1.x - lastDx;
                g.p1.lastY = g.p1.y - lastDy;
            }
        }
        g.levelTime = firstRow.tt;
        g.commandIndex = static_cast<unsigned>(firstRow.ci);
        g.tick = firstRow.t;
        bool resync = true;
        for (int i = 4; i < argc; ++i)
            if (!std::strcmp(argv[i], "--noresync")) resync = false;
        {
            std::vector<Diff> initialDiffs;
            compareRow(g.p1, firstRow, initialDiffs, 1e-4, 1e-9);
            if (!initialDiffs.empty()) {
                std::printf("initial state : %zu difference(s) before the first tick :\n", initialDiffs.size());
                for (auto const& d : initialDiffs)
                    std::printf("    %-22s sim=%.6f real=%.6f\n", d.what.c_str(), d.sim, d.real);
            }
        }
        int shown = 0;
        int cosmeticCount = 0;
        int cosmeticShown = 0;
        int firstDiv = -1;
        size_t row2Index = 0;
        if (!rec.rows2.empty())
            std::printf("dual : %zu player 2 rows (ticks %d..%d) compared too\n", rec.rows2.size(), rec.rows2.front().t,
                        rec.rows2.back().t);
        size_t const rowCount = rec.rows.size();
        int splitSteps = 0;
        std::unordered_map<int, RecRow const*> rowP2;
        if (w.twoPlayer)
            for (auto const& row2 : rec.rows2) rowP2[row2.t] = &row2;
        auto buttonsOf = [&](RecRow const& row) -> uint8_t {
            uint8_t buttons = row.pressed() ? 1 : 0;
            auto const it = rowP2.find(row.t);
            RecRow const* const row2 = it != rowP2.end() ? it->second : nullptr;
            if (row2 && row2->pressed()) buttons |= 2;
            return static_cast<uint8_t>(buttons | swiftCode(row.swift, row2 ? row2->swift : std::string()));
        };

        for (size_t i = 0; i + 1 < rowCount; ++i) {
            if (rec.rows[i].t > untilTick) {
                std::printf("[orb] stop at tick %d, player (%.1f, %.1f)\n", rec.rows[i].t, g.p1.x, g.p1.y);
                for (size_t k = 0; k < w.objs.size(); ++k) {
                    Obj const& obj = w.objs[k];
                    if (!obj.isRing() && !obj.isPad()) continue;
                    Point const realPos = g.obj(static_cast<int>(k)).getRealPosition();
                    double const px = realPos.x;
                    double const py = realPos.y;
                    if (std::fabs(px - g.p1.x) < 400.0 && std::fabs(py - g.p1.y) < 400.0)
                        std::printf("[orb] uid %d id %d (%.1f, %.1f) start (%.1f, %.1f)%s\n", obj.uid, obj.id, px, py,
                                    obj.x, obj.y, g.obj(static_cast<int>(k)).disabled() ? " disabled" : "");
                }
                break;
            }
            RecRow const& cur0 = rec.rows[i];
            RecRow const& cur = cur0;
            RecRow const& next = rec.rows[i + 1];
            uint8_t button = buttonsOf(next);
            static std::vector<int> const holdAt = intListEnv("APSIM_HOLDAT");
            if (std::find(holdAt.begin(), holdAt.end(), cur.t) != holdAt.end()) button |= 1;
            static std::vector<int> const watchUids = intListEnv("APSIM_WATCHP");
            static int const watchFrom = std::getenv("APSIM_WATCHFROM") ? std::atoi(std::getenv("APSIM_WATCHFROM")) : 0;
            if (!watchUids.empty() && cur.t >= watchFrom)
                for (int uid : watchUids)
                    if (GObj const o = g.objByUid(uid)) {
                        Point const rp = o.getRealPosition();
                        std::printf("  wp t=%d uid=%d x=%.4f y=%.4f p1x=%.4f cam=%.3f,%.3f\n", cur.t, uid, rp.x, rp.y, g.p1.x, g.cam.px, g.cam.py);
                    }
            uint8_t const curHeld = buttonsOf(cur);
            int const gap = next.ci - cur.ci;
            int const splits = gap > 2 ? (gap - 2) / 2 : 0;
            g_trace = (traceTick >= 0 && cur.t >= traceTick && cur.t <= traceEnd);
            if (g_trace)
                std::printf("tick %d : collision trace (player x=%.3f y=%.3f yv=%.4f rot=%.2f mode=%c)\n", cur.t,
                            g.p1.x, g.p1.y, g.p1.yVelocity, g.p1.rotation, modeChar(g.p1));
            if (splits > 0) {
                float const halfDt = w.stepScaleF() * 0.5f;
                stepTick(g, curHeld);
                for (int sidx = 0; sidx < splits; ++sidx) {
                    stepTickDt(g, curHeld, halfDt, true);
                    stepTickDt(g, (sidx == splits - 1) ? button : curHeld, halfDt, true);
                }
                ++splitSteps;
            } else {
                stepTick(g, button);
            }
            if (spawnsFirst && !g.died && !g.completed)
                stepPre(g, w.stepScaleF() * (g.timeWarp < 1.f ? g.timeWarp : 1.f), false);
            g_trace = false;
            compareObjects(g, tl, next.t, objCmp);
            if (next.hasRng && next.p == 1 && g.rng != next.rng) {
                static int rngReports = 0;
                if (rngReports++ < 5)
                    std::printf("rng : tick %d sim %u real %u%s\n", next.t, g.rng, next.rng,
                                g.world->hasRandom ? "" : " (level without random trigger)");
                if (!rngFree) g.rng = next.rng;
            }

            std::vector<Diff> diffs;
            bool onlyCosmetic = compareRow(g.p1, next, diffs, 1e-4, 1e-9) && !diffs.empty();
            RecRow const* next2 = nullptr;
            while (row2Index < rec.rows2.size() && rec.rows2[row2Index].t < next.t) ++row2Index;
            if (row2Index < rec.rows2.size() && rec.rows2[row2Index].t == next.t) next2 = &rec.rows2[row2Index];
            if (next2) {
                if (!g.isDualMode) {
                    diffs.push_back({"p2 : dual (sim) vs present (real)", 0, 1, false});
                    onlyCosmetic = false;
                } else {
                    std::vector<Diff> p2Diffs;
                    bool const p2NoHardDiff = compareRow(g.p2, *next2, p2Diffs, 1e-4, 1e-9);
                    for (auto& d : p2Diffs) {
                        d.what = "p2 " + d.what;
                        diffs.push_back(d);
                    }
                    if (!p2Diffs.empty() && !p2NoHardDiff)
                        onlyCosmetic = false;
                    else if (!p2Diffs.empty() && diffs.size() == p2Diffs.size())
                        onlyCosmetic = true;
                }
            } else if (g.isDualMode && !rec.rows2.empty() && next.t > rec.rows2.front().t &&
                       next.t < rec.rows2.back().t) {
                diffs.push_back({"p2 : present (sim) vs absent (real)", 1, 0, false});
                onlyCosmetic = false;
            }
            if (g.died && next.t != rec.deathTick && rec.deathTick >= 0 && static_cast<int>(i) + 1 < rec.deathTick) {
                diffs.push_back({"early death (sim)", static_cast<double>(g.killerUid),
                                 static_cast<double>(rec.deathKiller), false});
            }
            if (onlyCosmetic &&
                !(g.died && next.t != rec.deathTick && rec.deathTick >= 0 && static_cast<int>(i) + 1 < rec.deathTick)) {
                ++cosmeticCount;
                if (cosmeticShown < 3) {
                    ++cosmeticShown;
                    std::printf("tick %d : cosmetic mismatch", rec.rows[i].t);
                    for (auto const& d : diffs) std::printf(" ; %s sim=%.3f real=%.3f", d.what.c_str(), d.sim, d.real);
                    std::printf("\n");
                }
                diffs.clear();
            }
            if (!diffs.empty()) {
                if (firstDiv < 0) firstDiv = static_cast<int>(i);
                if (shown < maxDiffs) {
                    std::printf("tick %d (button %d) : %zu difference(s)\n", rec.rows[i].t, button ? 1 : 0,
                                diffs.size());
                    for (auto const& d : diffs)
                        std::printf("    %-22s sim=%.6f real=%.6f\n", d.what.c_str(), d.sim, d.real);
                    ++shown;
                }
                if (!keepGoing) {
                    if (shown <= maxDiffs)
                        std::printf("    (next real state : x=%.4f y=%.4f yv=%.6f mode=%c flags=%08x ; resync)\n",
                                    next.x, next.y, next.yv, next.mode, next.flags);
                    if (resync) {
                        applyRow(g.p1, next, true);
                        if (next2 && g.isDualMode) applyRow(g.p2, *next2, true);
                        g.p1.lastX = rec.rows[i].nx;
                        g.p1.lastY = rec.rows[i].ny;
                    }
                    if (shown >= maxDiffs) break;
                }
            } else if (verbose) {
                std::printf("tick %d ok : x=%.3f y=%.3f yv=%.4f speed=%.2f parked=%.2f\n", rec.rows[i].t, g.p1.x,
                            g.p1.y, g.p1.yVelocity, g.p1.playerSpeed, g.parkedSpeed);
            }
            if (g.died) {
                std::printf("sim : died at tick %d (object uid %d) ; real : died at tick %d (uid %d)\n", g.tick - 1,
                            g.killerUid, rec.deathTick, rec.deathKiller);
                if (!keepGoing && resync && next.t != rec.deathTick && shown < maxDiffs) {
                    g.died = false;
                    g.playerDied = false;
                    g.killerUid = 0;
                    g.p1.isDead = false;
                    g.p2.isDead = false;
                    applyRow(g.p1, next, true);
                    g.p1.lastX = rec.rows[i].nx;
                    g.p1.lastY = rec.rows[i].ny;
                    continue;
                }
                break;
            }
            if (g.completed) {
                std::printf(
                        "sim : level complete at real tick %d (x=%.1f, length %.1f) ; recording : end \"%s\" at tick "
                        "%d\n",
                        next.t, g.p1.x, w.length, rec.endWhy.c_str(), rec.rows.back().t);
                break;
            }
        }
        if (!g.died && rec.deathTick >= 0 && rec.deathTick >= rec.rows.back().t) {
            g_trace = (traceTick >= 0 && rec.rows.back().t >= traceTick && rec.rows.back().t <= traceEnd);
            stepTick(g, static_cast<uint8_t>((rec.deathHeld >= 0 ? rec.deathHeld != 0 : rec.rows.back().pressed()) |
                                             swiftCode(rec.deathSwift, "")));
            g_trace = false;
            if (g.died) {
                bool same = g.killerUid == rec.deathKiller;
                if (!same && rec.deathKiller == 0 && g.killerUid != 0) {
                    auto killer = g.objByUid(g.killerUid);
                    same = killer &&
                           (killer.getType() == Solid || killer.getType() == Breakable || killer.getType() == Slope);
                }
                std::printf("sim : died at tick %d (object uid %d) ; real : died at tick %d (uid %d) -> %s\n",
                            g.tick - 1, g.killerUid, rec.deathTick, rec.deathKiller, same ? "same" : "DIFFERENT");
            } else {
                std::printf(
                        "sim : still alive after tick %d while the real player dies at tick %d (uid %d) : x=%.3f "
                        "y=%.3f yv=%.4f\n",
                        g.tick - 1, rec.deathTick, rec.deathKiller, g.p1.x, g.p1.y, g.p1.yVelocity);
            }
        }
        if (splitSteps) std::printf("(%d steps split in two by clicks between steps)\n", splitSteps);
        if (cosmeticCount)
            std::printf("(%d tick(s) with a cosmetic mismatch : rotation, fallSpeed, last portal or snap distance)\n",
                        cosmeticCount);

        if (g.trig.on) {
            auto const& heavy = g.trig.r();
            std::printf(
                    "trigger state (end) : %zu commands, %zu group offsets, %zu own objects, %zu changed cells, %zu "
                    "groups off, %zu pending spawns, %zu counters, %zu collisions, %zu touches\n",
                    heavy.M().cmds.size(), heavy.M().groupOff.size(),
                    g.trig.rd().objDyn.size() + (g.trig.pv ? g.trig.pv->dyn.items.size() : 0), heavy.M().cellOv.size(),
                    static_cast<size_t>(heavy.offCount), heavy.spawnQueue.size(), heavy.items.size(),
                    heavy.collisions.size(), heavy.touches.size());
            if (objCmp.ticksWithDiff == 0) {
                std::printf("objects : same as the timeline on every tick\n");
            } else {
                std::printf("objects : %d tick(s) with a mismatch (first : tick %d)\n", objCmp.ticksWithDiff,
                            objCmp.firstTick);
                std::vector<std::pair<int, int>> byFirstTick;
                for (auto const& [u, stats] : objCmp.per) byFirstTick.push_back({stats.first, u});
                std::sort(byFirstTick.begin(), byFirstTick.end());
                int shownGame = 0;
                int shownDeco = 0;
                int gameObjCount = 0;
                for (auto const& [f, u] : byFirstTick) {
                    GObj o = g.objByUid(u);
                    if (!o) continue;
                    bool anyRelevant = false;
                    for (short gr : g.world->groupsOf(*o.o)) {
                        if (g.world->relevantGroup(gr)) {
                            anyRelevant = true;
                            break;
                        }
                    }
                    bool const posTrig = o.o->type == Modifier && !o.o->touchTriggered;
                    bool const game = !o.o->decoration && !o.o->uiObject && anyRelevant && !posTrig;
                    if (game) ++gameObjCount;
                    if (game ? shownGame++ < 80 : shownDeco++ < 20) {
                        auto const& stats = objCmp.per[u];
                        std::printf(
                                "  [object] uid %d id %d type %d cls %d %s : ticks %d..%d (%d), max gap %.4f, max rot "
                                "%.2f%s\n",
                                u, o.o->id, o.o->type, o.o->cls, game ? "GAME" : "decoration", stats.first, stats.last,
                                stats.n, stats.maxD, stats.maxR, stats.dis ? ", different on/off state" : "");
                    }
                }
                std::printf("objects : %zu object(s) with a mismatch, %d of them matter for the player\n",
                            byFirstTick.size(), gameObjCount);
            }
        }
        if (firstDiv < 0)
            std::printf("OK : %zu identical ticks\n", rowCount - 1);
        else
            std::printf("first divergence : tick %d / %zu\n", firstDiv, rowCount - 1);
        return firstDiv < 0 ? 0 : 3;
    }

    // square object for the synthetic levels, centered on (x, y), 30x30 block by default
    Obj makeBlock(int uid, float x, float y, int type = Solid, float width = 30, float height = 30) {
        Obj o;
        o.uid = uid;
        o.id = 1;
        o.type = type;
        o.cls = 0;
        o.x = x;
        o.y = y;
        o.posX = x;
        o.posY = y;
        o.width = width;
        o.height = height;
        o.rect = Rect{x - width * 0.5f, y - height * 0.5f, width, height};
        o.startX = x;
        o.startY = y;
        return o;
    }

    // counts the failed checks of a self test and prints one line per check
    struct Checks {
        int failures = 0;
        void operator()(bool ok, char const* what) {
            std::printf("  [%s] %s\n", ok ? "ok" : "FAILED", what);
            if (!ok) ++failures;
        }
    };

    // true when a and b differ by less than tolerance
    bool near(double a, double b, double tolerance = 1e-3) { return std::fabs(a - b) < tolerance; }

    // "apsim synth": self test on a small handmade level (jump, block, spike, wall), plus the speed of the
    // simulator when measureSpeed; returns the number of failed checks
    int cmdSynth(bool measureSpeed) {
        Checks check;
        World w;
        w.levelName = "synth";
        w.length = 3000;
        w.maxGameplayY = 2400;
        w.startX = 0;
        w.startY = 105;
        w.objs.push_back(makeBlock(1, 600, 105));
        w.objs.push_back(makeBlock(2, 630, 105));
        {
            Obj spike = makeBlock(3, 900, 105, Hazard, 6, 12);
            spike.id = 8;
            w.objs.push_back(spike);
        }
        w.objs.push_back(makeBlock(4, 1200, 105));
        w.objs.push_back(makeBlock(5, 1200, 135));
        w.build();
        Game g;
        setupGame(g, w);
        std::printf("synth : start x=%.1f y=%.1f, ground=%.1f\n", g.p1.x, g.p1.y, 90.f + g.p1.hitboxSize * 0.5f);
        for (int i = 0; i < 20; ++i) stepTick(g, false);
        std::printf("after 20 ticks : x=%.3f y=%.3f yv=%.4f onGround=%d\n", g.p1.x, g.p1.y, g.p1.yVelocity,
                    g.p1.isOnGround);
        check(g.p1.isOnGround && near(g.p1.y, 105.0) && g.p1.yVelocity == 0.0, "cube : rests on the ground");

        stepTick(g, true);
        std::printf("jump : yv=%.4f y=%.3f\n", g.p1.yVelocity, g.p1.y);
        check(near(g.p1.yVelocity, 10.964), "cube : jump speed of the game (10.964)");
        int ticks = 0;
        float apex = g.p1.y;
        while (!g.p1.isOnGround && ticks < 400) {
            stepTick(g, false);
            apex = std::max(apex, g.p1.y);
            ++ticks;
        }
        std::printf("landing after %d ticks (%.3f s), apex y=%.3f, x=%.3f\n", ticks, ticks / 240.0, apex, g.p1.x);
        check(ticks == 102 && near(apex, 168.847), "cube : a jump lasts 102 ticks and peaks at y 168.847");

        g.reset();
        while (g.p1.x < 600 - 118 && !g.died) stepTick(g, false);
        stepTick(g, true);
        while (!g.p1.isOnGround && !g.died && g.p1.x < 700) stepTick(g, false);
        std::printf("block : x=%.3f y=%.3f (expected 135) lastGround=%d dead=%d\n", g.p1.x, g.p1.y,
                    g.p1.lastGroundObject, g.died);
        check(!g.died && near(g.p1.y, 135.0), "cube : lands on top of a block");

        g.reset();
        g.p1.x = 700;
        g.p1.lastX = 700;
        while (!g.died && g.p1.x < 1000) stepTick(g, false);
        std::printf("spike : dead=%d killer=%d at x=%.3f (tick %d)\n", g.died, g.killerUid, g.p1.x, g.tick);
        check(g.died && g.killerUid == 3, "cube : a spike kills");

        g.reset();
        g.p1.x = 700;
        g.p1.lastX = 700;
        while (!g.died && g.p1.x < 900 - 90) stepTick(g, false);
        stepTick(g, true);
        while (!g.died && g.p1.x < 1000) stepTick(g, false);
        std::printf("jump onto a spike : dead=%d x=%.3f y=%.3f\n", g.died, g.p1.x, g.p1.y);
        check(!g.died, "cube : a jump clears the spike");

        g.reset();
        g.p1.x = 1000;
        g.p1.lastX = 1000;
        while (!g.died && g.p1.x < 1300) stepTick(g, false);
        std::printf("wall : dead=%d killer=%d at x=%.3f\n", g.died, g.killerUid, g.p1.x);
        check(g.died && g.killerUid == 4, "cube : running into a wall kills");

        if (measureSpeed) {
            std::mt19937 rng(1);
            auto t0 = std::chrono::steady_clock::now();
            long done = 0;
            bool btn = false;
            g.reset();
            while (done < 2000000) {
                if ((rng() & 15) == 0) btn = !btn;
                stepTick(g, btn);
                ++done;
                if (g.died || g.completed) g.reset();
            }
            double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("speed : %.0f ticks/s (one core)\n", done / seconds);
        }
        return check.failures;
    }

    std::atomic<int> g_liveSearchTick{0};

    // "apsim solve": searches a full path through the level (what F3 does in the mod), 0 if found
    int cmdSolve(int argc, char** argv) {
        if (argc < 3) {
            std::fprintf(stderr,
                         "usage: apsim solve <level.objects.jsonl> [--rec recording.jsonl] [--threads N] [--beam N] "
                         "[--maxbeam N] [--gap N] [--time S | --steps N] [--salt N] [--no-swift] [--no-anti-secret-way] [--find-secret-ways] [--max-presses N] [--max-cps N] [--max-rate N] [--out macro.txt]\n");
            return 2;
        }
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        printTriggerStatus(w);
        for (auto const& m : w.menus) {
            std::printf("settings menu : item %d (%s) :", m.item, m.kind.c_str());
            for (auto const& op : m.options)
                std::printf(" [%s -> %d%s]", op.label.c_str(), op.value,
                            (m.hasPrefer && op.value == m.prefer)                                     ? ", wanted"
                            : std::find(m.forbid.begin(), m.forbid.end(), op.value) != m.forbid.end() ? ", forbidden"
                                                                                                      : "");
            std::printf("\n");
        }
        if (!w.ldmTouch.empty()) {
            std::printf("low detail : %zu object(s) labeled \"ldm\" never touched :", w.ldmTouch.size());
            for (int i : w.ldmTouch) std::printf(" %d", w.objs[static_cast<size_t>(i)].uid);
            std::printf("\n");
        }

        SearchOptions opt;
        bool secretWays = false;
        opt.maxBeamWidth = 0;
        ap::render::RenderOptions renderOpt;
        auto parseRenderOpt = [&](int& i) -> bool {
            char const* a = argv[i];
            if (!std::strcmp(a, "--render-image") && i + 1 < argc) { renderOpt.imagePath = argv[++i]; return true; }
            if (!std::strcmp(a, "--render-video") && i + 1 < argc) { renderOpt.videoPath = argv[++i]; return true; }
            if (!std::strcmp(a, "--render-from") && i + 1 < argc) { ap::render::parseBound(argv[++i], renderOpt.fromPct, renderOpt.fromTick); return true; }
            if (!std::strcmp(a, "--render-to") && i + 1 < argc) { ap::render::parseBound(argv[++i], renderOpt.toPct, renderOpt.toTick); return true; }
            if (!std::strcmp(a, "--render-width") && i + 1 < argc) { renderOpt.width = std::atoi(argv[++i]); return true; }
            if (!std::strcmp(a, "--render-height") && i + 1 < argc) { renderOpt.height = std::atoi(argv[++i]); return true; }
            if ((!std::strcmp(a, "--render-res") || !std::strcmp(a, "--render-resolution")) && i + 1 < argc) { ap::render::parseResolution(argv[++i], renderOpt); return true; }
            if ((!std::strcmp(a, "--render-ppb") || !std::strcmp(a, "--render-px-per-block")) && i + 1 < argc) { renderOpt.pxPerBlock = std::atof(argv[++i]); return true; }
            if ((!std::strcmp(a, "--render-ppc") || !std::strcmp(a, "--render-px-per-coord")) && i + 1 < argc) { renderOpt.pxPerCoord = std::atof(argv[++i]); return true; }
            if (!std::strcmp(a, "--render-split") || !std::strcmp(a, "--render-image-split")) { renderOpt.splitImage = true; return true; }
            if (!std::strcmp(a, "--render-no-split")) { renderOpt.splitImage = false; return true; }
            if ((!std::strcmp(a, "--render-ghost-freq") || !std::strcmp(a, "--render-ghost-every")) && i + 1 < argc) { renderOpt.ghostFreq = std::max(1, std::atoi(argv[++i])); return true; }
            if (!std::strcmp(a, "--render-hitbox-trail")) {
                renderOpt.hitboxTrail = true;
                if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9') renderOpt.hitboxTrailFreq = std::max(1, std::atoi(argv[++i]));
                return true;
            }
            if (!std::strcmp(a, "--render-no-hitbox-trail")) { renderOpt.hitboxTrail = false; return true; }
            if ((!std::strcmp(a, "--render-hitbox-trail-freq") || !std::strcmp(a, "--render-trail-freq")) && i + 1 < argc) {
                renderOpt.hitboxTrail = true;
                renderOpt.hitboxTrailFreq = std::max(1, std::atoi(argv[++i]));
                return true;
            }
            if ((!std::strcmp(a, "--render-hitbox-trail-interval") || !std::strcmp(a, "--render-trail-interval")) && i + 1 < argc) {
                renderOpt.hitboxTrail = true;
                renderOpt.hitboxTrailInterval = std::max(0.001, std::atof(argv[++i]));
                return true;
            }
            if ((!std::strcmp(a, "--render-player-thickness") || !std::strcmp(a, "--render-hitbox-thickness") || !std::strcmp(a, "--render-player-hitbox-thickness")) && i + 1 < argc) {
                renderOpt.playerHitboxThickness = std::max(0.5, std::atof(argv[++i]));
                return true;
            }
            if (!std::strcmp(a, "--render-fps") && i + 1 < argc) { renderOpt.fps = std::atoi(argv[++i]); return true; }
            if (!std::strcmp(a, "--render-speed") && i + 1 < argc) { renderOpt.speed = std::atof(argv[++i]); return true; }
            if (!std::strcmp(a, "--render-zoom") && i + 1 < argc) { renderOpt.zoom = std::atof(argv[++i]); return true; }
            if (!std::strcmp(a, "--render-hitboxes")) { renderOpt.showHitboxes = true; return true; }
            if (!std::strcmp(a, "--render-no-hitboxes")) { renderOpt.showHitboxes = false; return true; }
            if (!std::strcmp(a, "--render-objects")) { renderOpt.showObjects = true; return true; }
            if (!std::strcmp(a, "--render-no-objects")) { renderOpt.showObjects = false; return true; }
            if (!std::strcmp(a, "--render-trail")) { renderOpt.showTrail = true; return true; }
            if (!std::strcmp(a, "--render-no-trail")) { renderOpt.showTrail = false; return true; }
            if (!std::strcmp(a, "--render-inputs")) { renderOpt.showInputs = true; return true; }
            if (!std::strcmp(a, "--render-no-inputs")) { renderOpt.showInputs = false; return true; }
            if (!std::strcmp(a, "--render-hud")) { renderOpt.showHud = true; return true; }
            if (!std::strcmp(a, "--render-no-hud")) { renderOpt.showHud = false; return true; }
            if (!std::strcmp(a, "--render-no-ghosts")) { renderOpt.showMovingGhosts = false; return true; }
            return false;
        };
        char const* outPath = nullptr;
        char const* recPath = nullptr;
        char const* ctxRec = nullptr;
        char const* fromRec = nullptr;
        int fromTick = -1;
        char const* prefixPath = nullptr;
        int prefixTicks = 0;
        double liveRate = 0;
        int legacyCadence = 0;
        double tpsArg = -1.0;
        bool hasSeedArg = false;
        uint32_t seedArg = 0;
        for (int i = 3; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--rec") && i + 1 < argc)
                recPath = argv[++i];
            else if (!std::strcmp(argv[i], "--cadence") && i + 1 < argc)
                legacyCadence = std::max(1, std::atoi(argv[++i]));
            else if (!std::strcmp(argv[i], "--from-rec") && i + 2 < argc) {
                fromRec = argv[++i];
                fromTick = std::atoi(argv[++i]);
            } else if (!std::strcmp(argv[i], "--ctx") && i + 1 < argc)
                ctxRec = argv[++i];
            else if (!std::strcmp(argv[i], "--prefix") && i + 2 < argc) {
                prefixPath = argv[++i];
                prefixTicks = std::atoi(argv[++i]);
            } else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc)
                opt.threads = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--tune") && i + 1 < argc) {
                opt.threadChoices.clear();
                for (char const* p = argv[++i]; *p;) {
                    opt.threadChoices.push_back(std::atoi(p));
                    while (*p && *p != ',') ++p;
                    if (*p == ',') ++p;
                }
                for (int choice : opt.threadChoices) opt.threads = std::max(opt.threads, choice);
            } else if (!std::strcmp(argv[i], "--band") && i + 1 < argc)
                opt.bandCost = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--empty") && i + 1 < argc)
                opt.emptyCost = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--extent") && i + 2 < argc) {
                opt.extentCost = std::atoi(argv[++i]);
                opt.extentMargin = static_cast<float>(std::atof(argv[++i]));
            } else if (!std::strcmp(argv[i], "--portalcost") && i + 1 < argc)
                opt.missedPortalCost = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--flyexit") && i + 1 < argc)
                opt.flyExitCap = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--flytries") && i + 1 < argc)
                opt.flyExitTries = std::atoi(argv[++i]) != 0;
            else if (!std::strcmp(argv[i], "--boundcost") && i + 1 < argc)
                opt.boundCost = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--noportaldebt"))
                opt.portalDebt = false;
            else if (!std::strcmp(argv[i], "--waveexit") && i + 1 < argc)
                opt.waveExitReach = static_cast<float>(std::atof(argv[++i]));
            else if (!std::strcmp(argv[i], "--latespeed") && i + 1 < argc)
                opt.lateSpeedCost = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--tight") && i + 2 < argc) {
                opt.tightCost = std::atoi(argv[++i]);
                opt.tightCost2 = std::atoi(argv[++i]);
            } else if (!std::strcmp(argv[i], "--orbcost") && i + 1 < argc)
                opt.missedOrbCost = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--beam") && i + 1 < argc)
                opt.beamWidth = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--maxbeam") && i + 1 < argc)
                opt.maxBeamWidth = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--gap") && i + 1 < argc) {
                opt.minPressGap = std::atoi(argv[++i]);
                opt.scalePressGap = false;
            }
            else if (!std::strcmp(argv[i], "--maxsoft") && i + 1 < argc)
                opt.maxSoft = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--qy") && i + 1 < argc)
                opt.quantY = static_cast<float>(std::atof(argv[++i]));
            else if (!std::strcmp(argv[i], "--qv") && i + 1 < argc)
                opt.quantV = static_cast<float>(std::atof(argv[++i]));
            else if (!std::strcmp(argv[i], "--out") && i + 1 < argc)
                outPath = argv[++i];
            else if (!std::strcmp(argv[i], "--steps") && i + 1 < argc)
                opt.maxSteps = std::atol(argv[++i]);
            else if (!std::strcmp(argv[i], "--salt") && i + 1 < argc)
                opt.tieSalt = std::strtoull(argv[++i], nullptr, 0);
            else if (!std::strcmp(argv[i], "--time") && i + 1 < argc)
                opt.timeLimit = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--maxticks") && i + 1 < argc)
                opt.maxTicks = std::atol(argv[++i]);
            else if (!std::strcmp(argv[i], "--horizon") && i + 1 < argc)
                opt.horizonTicks = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--lag") && i + 1 < argc)
                opt.commitLag = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--tps") && i + 1 < argc)
                tpsArg = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) {
                seedArg = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
                hasSeedArg = true;
            }
            else if (!std::strcmp(argv[i], "--archive"))
                opt.archive = true;
            else if (!std::strcmp(argv[i], "--no-archive"))
                opt.archive = false;
            else if (!std::strcmp(argv[i], "--no-swift"))
                opt.swift.on = false;
            else if (!std::strcmp(argv[i], "--swift"))
                opt.swift.on = true;
            else if (!std::strcmp(argv[i], "--max-presses") && i + 1 < argc)
                opt.swift.maxPressesPerTick = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--max-cps") && i + 1 < argc)
                opt.maxCps = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--max-rate") && i + 1 < argc)
                opt.maxRate = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--center-clicks"))
                opt.centerClicks = true;
            else if (!std::strcmp(argv[i], "--human"))
                opt.humanClicks = true;
            else if (!std::strcmp(argv[i], "--anti-secret-way"))
                opt.antiSecretWay = true;
            else if (!std::strcmp(argv[i], "--no-anti-secret-way"))
                opt.antiSecretWay = false;
            else if (!std::strcmp(argv[i], "--find-secret-ways"))
                secretWays = opt.antiSecretWay = true;
            else if (!std::strcmp(argv[i], "--nofragile")) {
                opt.fragileCost = 0;
                opt.fragileObbCost = 0;
            } else if (!std::strcmp(argv[i], "--live")) {
                liveRate = (i + 1 < argc && argv[i + 1][0] != '-') ? std::atof(argv[++i]) : 1.0;
            } else if (parseRenderOpt(i)) {
            } else if (!std::strcmp(argv[i], "--touch") && i + 1 < argc) {
                std::string list = argv[++i];
                size_t pos = 0;
                while (pos < list.size()) {
                    size_t const comma = list.find(',', pos);
                    int const uid = std::atoi(
                            list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos).c_str());
                    if (uid > 0 && uid <= w.uidMax && w.byUid[static_cast<size_t>(uid)] >= 0)
                        opt.mustTouch.push_back(w.byUid[static_cast<size_t>(uid)]);
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
            }
        }
        if (opt.maxBeamWidth <= 0) opt.maxBeamWidth = std::max(opt.beamWidth * 16, 6400);
        Recording rec;
        Timeline tl;
        if (recPath) {
            if (!loadRecording(recPath, rec, &err)) {
                std::fprintf(stderr, "recording : %s\n", err.c_str());
                return 1;
            }
            timelineFromRecording(rec, w, tl, 1);
        }
        applyModFrames(w, legacyCadence);
        if (tpsArg > 0.0) {
            w.setTps(tpsArg);
            opt.tps = w.tps;
            std::printf("tps : %.4f\n", w.tps);
        } else {
            opt.tps = w.tps;
        }
        if (ctxRec || fromRec) {
            Recording ctxRecording;
            if (loadRecording(ctxRec ? ctxRec : fromRec, ctxRecording, &err)) applyAttemptContext(ctxRecording, w);
        }
        Game g;
        setupGame(g, w);
        if (hasSeedArg) {
            g.rngSeed = seedArg;
            g.reset();
        }
        if (w.hasRandom || w.tpMulti) {
            int const rDraws = g.resetDraws();
            if (w.tpMulti && w.tpRngKnown)
                std::printf("rng seed : 0x%08x (init=0x%08x, resetDraws=%d), tp rng seed : 0x%08llx\n",
                            g.rngSeed, g.rng, rDraws, static_cast<unsigned long long>(w.tpRngSeed));
            else
                std::printf("rng seed : 0x%08x (init=0x%08x, resetDraws=%d)\n",
                            g.rngSeed, g.rng, rDraws);
        }

        if (fromRec) {
            Recording fromRecording;
            if (!loadRecording(fromRec, fromRecording, &err)) {
                std::fprintf(stderr, "recording : %s\n", err.c_str());
                return 1;
            }
            if (fromRecording.rows.empty()) return 1;
            if (fromRecording.rows[0].t > 0) {
                Game fastForward;
                setupGame(fastForward, w);
                fastForward.ignoreDamage = true;
                while (fastForward.tick < fromRecording.rows[0].t) stepTick(fastForward, false);
                g.trig = fastForward.trig;
                for (auto const& e : fastForward.objState.items)
                    if (isSpawnableTrigger(w.objs[static_cast<size_t>(e.first)].id)) g.objState[e.first] = e.second;
            }
            applyRow(g.p1, fromRecording.rows[0], true);
            g.levelTime = fromRecording.rows[0].tt;
            g.commandIndex = static_cast<unsigned>(fromRecording.rows[0].ci);
            g.tick = fromRecording.rows[0].t;
            for (size_t i = 0; i + 1 < fromRecording.rows.size() && fromRecording.rows[i].t < fromTick; ++i) {
                int const gap = fromRecording.rows[i + 1].ci - fromRecording.rows[i].ci;
                int const splits = gap > 2 ? (gap - 2) / 2 : 0;
                bool const button = fromRecording.rows[i + 1].pressed();
                if (splits > 0) {
                    float const halfDt = w.stepScaleF() * 0.5f;
                    stepTick(g, fromRecording.rows[i].pressed());
                    for (int k = 0; k < splits; ++k) {
                        stepTickDt(g, fromRecording.rows[i].pressed(), halfDt, true);
                        stepTickDt(g, (k == splits - 1) ? button : fromRecording.rows[i].pressed(), halfDt, true);
                    }
                } else {
                    stepTick(g, button);
                }
                if (g.died) {
                    std::printf("start replay : died at tick %d\n", g.tick);
                    return 1;
                }
            }
            std::printf("start : recording state at tick %d (x=%.1f y=%.1f mode %c)\n", g.tick, g.p1.x, g.p1.y,
                        modeChar(g.p1));
            for (auto const& row : fromRecording.rows) {
                if (row.t == g.tick) {
                    std::vector<Diff> startDiffs;
                    compareRow(g.p1, row, startDiffs, 1e-4, 1e-9);
                    for (auto const& d : startDiffs)
                        std::printf("    start mismatch : %s sim=%.6f real=%.6f%s\n", d.what.c_str(), d.sim, d.real,
                                    d.cosmetic ? " (cosmetic)" : "");
                    break;
                }
            }
        }
        Game const g0 = g;

        if (char const* benchMac = std::getenv("APSIM_BENCHMAC")) {
            std::vector<uint8_t> const mac = readRoute(benchMac, true);
            int const reps =
                    std::max(1, std::getenv("APSIM_BENCHREPS") ? std::atoi(std::getenv("APSIM_BENCHREPS")) : 1);
            double stepSec = 0, copySec = 0;
            Game end;
            for (int r = 0; r < reps; ++r) {
                Game b = g;
                Game h;
                double segStep = 0;
                float segX = b.p1.x;
                for (size_t t = 0; t < mac.size() && !b.died && !b.completed; ++t) {
                    auto const c0 = std::chrono::steady_clock::now();
                    h = b;
                    auto const c1 = std::chrono::steady_clock::now();
                    stepTick(h, mac[t]);
                    auto const c2 = std::chrono::steady_clock::now();
                    b = std::move(h);
                    copySec += std::chrono::duration<double>(c1 - c0).count();
                    double const s = std::chrono::duration<double>(c2 - c1).count();
                    stepSec += s;
                    segStep += s;
                    if (r == 0 && (t + 1) % 512 == 0) {
                        std::printf("  bench tick %zu x %.0f..%.0f : %.1f us/tick\n", t + 1, segX, b.p1.x,
                                    segStep * 1e6 / 512);
                        segStep = 0;
                        segX = b.p1.x;
                    }
                }
                end = b;
            }
            std::printf(
                    "bench : %d x %zu ticks, step %.3f s, copy %.3f s ; end tick %d x %.6f y %.6f yv %.6f died %d "
                    "completed %d\n",
                    reps, mac.size(), stepSec, copySec, end.tick, static_cast<double>(end.p1.x),
                    static_cast<double>(end.p1.y), static_cast<double>(end.p1.yVelocity), end.died, end.completed);
            return 0;
        }

        std::vector<uint8_t> prefix;
        if (prefixPath) {
            std::vector<uint8_t> const route = readRoute(prefixPath);
            for (int i = 0; i < prefixTicks && i < static_cast<int>(route.size()) && !g.died; ++i) {
                uint8_t const buttons = route[static_cast<size_t>(i)];
                prefix.push_back(buttons);
                stepTick(g, buttons);
                opt.priorPath.push_back({g.p1.x, g.p1.y, static_cast<float>(g.tick)});
            }
            std::printf("start : tick %d of the macro (x=%.1f y=%.1f mode %c, dead=%d)\n", g.tick, g.p1.x, g.p1.y,
                        modeChar(g.p1), g.died);
        }
        std::printf("level %s : %zu objects, length %.1f (about %d ticks), start (%.1f, %.1f)\n", w.levelName.c_str(),
                    w.objs.size(), w.length,
                    static_cast<int>((w.length - 300.f) / (1.29825f * static_cast<float>(240.0 / w.tps))), g.p1.x, g.p1.y);

        std::atomic<int> played{0};
        std::atomic<int> playedAbs{0};
        int const liveBase = g.tick;
        playedAbs = liveBase;
        std::mutex liveMx;
        std::vector<uint8_t> livePlan;
        std::atomic<bool> searchDone{false};
        int lostAttempts = 0;
        int stalls = 0;
        double stallSec = 0;
        double firstPublish = -1;
        double maxStall = 0;
        std::atomic<int> attemptGen{0};
        int unexpectedDeaths = 0;
        std::atomic<int> lostAt{-1};
        std::atomic<int> lostAtAbs{-1};
        auto attemptT0 = std::chrono::steady_clock::now();
        double startWaitSec = 0;
        auto markLost = [&](int at) {
            if (std::getenv("APSIM_LOSTPLAN")) {
                std::ofstream lostFile(std::string(std::getenv("APSIM_LOSTPLAN")) + std::to_string(lostAttempts) + ".mac");
                lostFile << routeText(livePlan);
                lostFile << "\n";
            }
            lostAt = at;
            lostAtAbs = liveBase + at;
            attemptT0 = std::chrono::steady_clock::now();
        };
        Game const mirrorStart = g;
        std::thread gameThread;
        auto const liveT0 = std::chrono::steady_clock::now();
        static std::atomic<bool> starving{false};
        static std::atomic<bool> holding{false};
        if (liveRate > 0) {
            opt.playedTicks = &playedAbs;
            opt.starving = &starving;
            opt.holding = &holding;
            opt.maxLead = 0;
            opt.commitInterval = 120;
            opt.waitFor = &lostAtAbs;
            opt.onPrefix = [&](std::vector<uint8_t> const& prefix) {
                std::lock_guard<std::mutex> lock(liveMx);
                if (firstPublish < 0)
                    firstPublish = std::chrono::duration<double>(std::chrono::steady_clock::now() - liveT0).count();
                int const p = played.load();
                bool lost = static_cast<int>(prefix.size()) < p ||
                            !std::equal(livePlan.begin(),
                                        livePlan.begin() + std::min<long>(p, static_cast<long>(livePlan.size())),
                                        prefix.begin());
                if (lost) {
                    ++lostAttempts;
                    ++attemptGen;
                    markLost(p);
                    played = 0;
                    playedAbs = liveBase;
                    std::printf("  [live] attempt lost : prefix %zu, played %d\n", prefix.size(), p);
                }
                livePlan = prefix;
            };
            gameThread = std::thread([&] {
                auto last = std::chrono::steady_clock::now();
                double tickAcc = 0;
                bool stalled = false;
                double stallStart = 0;
                while (!searchDone.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    auto const now = std::chrono::steady_clock::now();
                    double const dt = std::chrono::duration<double>(now - last).count();
                    last = now;
                    std::lock_guard<std::mutex> lock(liveMx);
                    int const available = static_cast<int>(livePlan.size());
                    {
                        static double nextReport = 15.0;
                        double const elapsed = std::chrono::duration<double>(now - liveT0).count();
                        if (debugOptions().check && elapsed >= nextReport) {
                            nextReport += 15.0;
                            std::printf(
                                    "  [live] %.0f s : player at tick %d, plan up to %d, search at tick %d, %d "
                                    "attempt(s) lost\n",
                                    elapsed, played.load(), available, g_liveSearchTick.load(), lostAttempts);
                            std::fflush(stdout);
                        }
                    }
                    constexpr double kStartWaitSec = 30.0;
                    if (played.load() == 0 && std::chrono::duration<double>(now - liveT0).count() < kStartWaitSec &&
                        g_liveSearchTick.load() - liveBase < kStartLead)
                        continue;
                    {
                        constexpr double kLostWaitSec = 120.0;
                        if (played.load() == 0 && lostAt >= 0 &&
                            std::chrono::duration<double>(now - attemptT0).count() < kLostWaitSec &&
                            g_liveSearchTick.load() - liveBase < lostAt.load() + 480) {
                            startWaitSec += dt;
                            continue;
                        }
                    }
                    if (available <= played.load() + 1) {
                        if (firstPublish >= 0) {
                            stallSec += dt;
                            if (!stalled) {
                                stalled = true;
                                ++stalls;
                                stallStart = stallSec;
                            }
                            maxStall = std::max(maxStall, stallSec - stallStart);
                        }
                        if (stalled && stallSec - stallStart > 0.75) starving = true;
                        static int holdSeenTick = -1;
                        static double holdSeenAt = 0;
                        if (g_liveSearchTick.load() != holdSeenTick) {
                            holdSeenTick = g_liveSearchTick.load();
                            holdSeenAt = stallSec;
                        }
                        bool const holdOn = holding.load() && stallSec - holdSeenAt < 30.0;
                        static double noHoldSince = 0;
                        static bool heldThisWait = false;
                        static double waitStartSeen = -1;
                        if (waitStartSeen != stallStart) {
                            waitStartSeen = stallStart;
                            heldThisWait = false;
                            noHoldSince = stallStart;
                        }
                        if (holdOn) {
                            heldThisWait = true;
                            noHoldSince = stallSec;
                        }
                        double const maxWait = holdOn ? 300.0 : heldThisWait ? 30.0 : 4.0;
                        double const waitedNow = holdOn ? stallSec - stallStart : stallSec - noHoldSince;
                        if (stalled && waitedNow >= maxWait && played.load() > 0) {
                            if (debugOptions().check)
                                std::printf(
                                        "  [live] waited more than %.0f s at tick %d (search at tick %d) : attempt "
                                        "lost\n",
                                        maxWait, played.load(), g_liveSearchTick.load());
                            ++lostAttempts;
                            ++attemptGen;
                            markLost(played.load());
                            played = 0;
                            playedAbs = liveBase;
                            stalled = false;
                        }
                        continue;
                    }
                    if (stalled && debugOptions().check)
                        std::printf("  [live] waited %.2f s at tick %d (search at tick %d)\n", stallSec - stallStart,
                                    played.load(), g_liveSearchTick.load());
                    stalled = false;
                    starving = false;
                    {
                        static double slowSecs = -1.0;
                        static double slowRate = 0.0;
                        if (slowSecs < 0.0) {
                            slowSecs = 0.0;
                            if (char const* env = std::getenv("APSIM_LIVESLOW"))
                                std::sscanf(env, "%lf,%lf", &slowSecs, &slowRate);
                        }
                        double const elapsed = std::chrono::duration<double>(now - liveT0).count();
                        tickAcc += dt * w.tps * (elapsed < slowSecs ? slowRate : liveRate);
                    }
                    int const steps = static_cast<int>(tickAcc);
                    tickAcc -= steps;
                    played = std::min(available - 1, played.load() + steps);
                    playedAbs = liveBase + played.load();
                    static thread_local Game mirror = mirrorStart;
                    static thread_local int mirrorGen = 0;
                    if (mirrorGen != attemptGen.load()) {
                        mirror = mirrorStart;
                        mirrorGen = attemptGen.load();
                    }
                    std::vector<uint8_t> slice;
                    int const upTo = std::min(played.load(), available);
                    for (int t = mirror.tick - liveBase; t < upTo; ++t)
                        slice.push_back(livePlan[static_cast<size_t>(t)]);
                    int const genBefore = attemptGen.load();
                    liveMx.unlock();
                    for (uint8_t b : slice) {
                        if (mirror.died) break;
                        stepTick(mirror, b);
                    }
                    liveMx.lock();
                    if (mirror.died && genBefore == attemptGen.load()) {
                        ++unexpectedDeaths;
                        std::printf(
                                "  [live] death in the imitated game at tick %d (uid %d) ; plan up to %d - the "
                                "published plan doesn't lead where the search thought\n",
                                mirror.tick, mirror.killerUid, static_cast<int>(livePlan.size()));
                        ++lostAttempts;
                        ++attemptGen;
                        markLost(mirror.tick - liveBase);
                        played = 0;
                        playedAbs = liveBase;
                    }
                }
            });
        }

        static auto const tSolve0 = std::chrono::steady_clock::now();
        static int const progEvery = std::max(1, std::getenv("APSIM_PROG") ? std::atoi(std::getenv("APSIM_PROG")) : 4096);

        if (liveRate <= 0 && prefix.empty() && menuWanted(w)) {
            SearchOptions menuOpt = opt;
            menuOpt.menuGoal = true;
            menuOpt.persistChangeCost = 0;
            menuOpt.horizonTicks = 4800;
            menuOpt.timeLimit = 30.0;
            SearchResult menuResult = searchPath(g, menuOpt);
            std::printf("settings attempt : %s ; %zu ticks, %d presses, %.1f s ; persistent items after :",
                        menuResult.menuDone ? "settings set" : ("FAILED (" + menuResult.why + ")").c_str(),
                        menuResult.inputs.size(), menuResult.presses, menuResult.stats.seconds);
            for (auto const& e : menuResult.persistAfter) std::printf(" %d=%d", e.first, e.second);
            std::printf("\n");
            if (menuResult.menuDone) {
                if (outPath) {
                    std::ofstream menuFile(std::string(outPath) + ".settings.txt");
                    menuFile << routeText(menuResult.inputs);
                    menuFile << "\n";
                }
                w.persistentItems = menuResult.persistAfter;
                Game g2;
                setupGame(g2, w);
                g = g2;
            }
        }

        auto progressCb = [](int t, int n) {
            g_liveSearchTick = t;
            if ((t % progEvery) == 0)
                std::printf("  tick %d : %d states (%.1f s)\n", t, n,
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - tSolve0).count());
            static int const stopAt = std::getenv("APSIM_STOPAT") ? std::atoi(std::getenv("APSIM_STOPAT")) : 0;
            if (stopAt > 0 && t >= stopAt) {
                std::printf("stopat : tick %d reached after %.1f s\n", t,
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - tSolve0).count());
                std::fflush(stdout);
                std::_Exit(0);
            }
        };
        SearchResult r = (liveRate <= 0 && prefix.empty()) ? solveWithDeathGimmick(g, opt, nullptr, progressCb)
                                                           : searchPath(g, opt, nullptr, progressCb);
        if (liveRate > 0) {
            int const baseBeam = opt.beamWidth;
            int beamMul = 1;
            while (!r.success && opt.timeLimit > 0) {
                double const used = std::chrono::duration<double>(std::chrono::steady_clock::now() - tSolve0).count();
                double const budget = opt.timeLimit - used;
                if (budget < 5.0) break;
                beamMul = std::min(beamMul * 2, 4);
                SearchOptions again = opt;
                again.beamWidth = baseBeam * beamMul;
                again.maxBeamWidth = std::max(again.beamWidth * 16, opt.maxBeamWidth);
                again.timeLimit = budget;
                std::printf("  [live] search restarted (beam x%d) after : %s\n", beamMul, r.why.c_str());
                r = searchPath(g, again, nullptr, [](int t, int) { g_liveSearchTick = t; });
            }
        }
        if (liveRate > 0) {
            searchDone = true;
            gameThread.join();
            std::printf(
                    "live (speed %.2f) : first prefix after %.3f s ; player at tick %d ; %d wait(s), %.2f s in total "
                    "(max %.2f s) ; %d attempt(s) lost, %d of them unexpected deaths ; %.1f s of waiting at the start "
                    "after a loss ; search paused %.1f s (lead > %d ticks)\n",
                    liveRate, firstPublish, played.load(), stalls, stallSec, maxStall, lostAttempts, unexpectedDeaths,
                    startWaitSec, r.stats.pausedSeconds, opt.maxLead);
        }
        std::printf(
                "result : %s (%s) ; %zu ticks, %d presses, %ld ticks simulated, max layer %d, %d widenings, %d soft "
                "restarts, %d back-offs, %.3f s\n",
                r.success ? "OK" : "FAILED", r.why.c_str(), r.inputs.size(), r.presses, r.stats.ticksSimulated,
                r.stats.maxLayer, r.stats.widenings, r.stats.softRestarts, r.stats.hardPops, r.stats.seconds);
        if (prefix.empty()) {
            SwiftRules const rules(opt.swift, w.tps, opt.maxCps, opt.maxRate);
            size_t const ok = ticksWithinRules(r.inputs, rules, heldButtons(g), true, {}, g.tick);
            if (ok < r.inputs.size()) std::printf("click limits : BROKEN at tick %zu\n", ok);
            else std::printf("click limits : kept\n");
            size_t const taken = search_impl::ticksWithPortals(g, r.inputs);
            if (taken < r.inputs.size()) std::printf("portals : one left out at tick %zu\n", taken);
            else std::printf("portals : all taken\n");
            bool whole = true;
            auto const waysFrom = std::chrono::steady_clock::now();
            if (opt.timeLimit > 0) opt.timeLimit = std::max(0.01, opt.timeLimit - std::chrono::duration<double>(waysFrom - tSolve0).count());
            auto const ways = secretWays && r.success ? searchSecretWays(g, r.inputs, opt, nullptr, {}, &whole) : findSecretWays(g, r.inputs);
            std::printf("secret ways : %zu (%s, %.1f s)\n", ways.size(), !secretWays ? "of this route" : whole ? "whole level searched" : "time ran out",
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - waysFrom).count());
            for (auto const& way : ways) std::printf("  %s\n", secretWayText(way).c_str());
        }
        if (r.stats.awayKills || r.stats.revisitKills || r.stats.stuckKills || r.stats.escapeKills)
            std::printf(
                    "rules : %ld state(s) killed off-level, %ld return(s) into the part already played dropped, %ld "
                    "state(s) trapped, %ld left the structure\n",
                    r.stats.awayKills, r.stats.revisitKills, r.stats.stuckKills, r.stats.escapeKills);
        if (r.stats.archiveRuns > 0)
            std::printf("archive : %d run(s), %.1f s, %d prefix(es) given back to the beam\n", r.stats.archiveRuns, r.stats.archiveSeconds,
                        r.stats.archiveHandOffs);
        if (r.stats.adaptTicks > 0)
            std::printf("adaptive beam : reduced %ld ticks out of %ld\n", r.stats.adaptNarrow, r.stats.adaptTicks);
        std::printf("debt : %d try(ies), %d debt(s) accepted, %ld ticks simulated for accepted debts (%.0f %%)\n",
                    r.stats.debtRungs, r.stats.debtAccepted, r.stats.debtTicks,
                    r.stats.ticksSimulated > 0 ? 100.0 * static_cast<double>(r.stats.debtTicks) /
                                                         static_cast<double>(r.stats.ticksSimulated)
                                               : 0.0);

        if (debugOptions().stats)
            std::printf(
                    "area trigger memo : %ld hits, %ld computations (%ld depending on y) ; cells : %ld hits, %ld "
                    "computations\n",
                    g_areaMemoStat[0].load(), g_areaMemoStat[1].load() + g_areaMemoStat[2].load(),
                    g_areaMemoStat[2].load(), g_areaMemoStat[3].load(), g_areaMemoStat[4].load());
        if (debugOptions().stats)
            std::printf(
                    "area trigger split : shared part %ld read back, %ld computed ; own part %ld read back, %ld "
                    "computed\n",
                    g_areaSplitStat[0].load(), g_areaSplitStat[1].load(), g_areaSplitStat[2].load(),
                    g_areaSplitStat[3].load());
        if (debugOptions().stats) {
            long hits;
            long miss;
            long hashes;
            trigMemoStats(hits, miss, hashes);
            std::printf("trigger memo (main thread) : %ld hits, %ld misses, %ld fingerprints computed\n", hits, miss,
                        hashes);
            std::printf("  time : expansion %.2f s, merge/prune %.2f s ; threads in use at the end %d\n", r.stats.expandSeconds,
                        r.stats.mergeSeconds, r.stats.threadsUsed);
            std::printf(
                    "  counters : heavy copies %ld, dyn copies %ld, dyn fingerprints %ld, follow-Y steps %ld, dyn "
                    "index %ld, re-sections %ld\n",
                    g_trigCounters[0], g_trigCounters[1], g_trigCounters[2], g_trigCounters[3], g_trigCounters[4],
                    g_trigCounters[5]);
            long const* memoDbg = trigMemoDbg();
            std::printf(
                    "  diag : lockP misses %ld, without memo %ld, commits dep0 %ld dep1 %ld dep2 %ld, spawn misses "
                    "%ld, side effects %ld, shared moves %ld\n",
                    memoDbg[0], memoDbg[1], memoDbg[2], memoDbg[3], memoDbg[4], memoDbg[5], memoDbg[6], memoDbg[7]);
        }
        if (debugOptions().stats) {
            long scanned;
            long movable;
            long calls;
            long kept;
            filterStats(scanned, movable, calls, kept);
            std::printf(
                    "pre-filter (main thread) : %ld calls, %.1f band entries / call, %.1f movables / call (%.1f "
                    "without a role), %.1f kept / call\n",
                    calls, calls ? double(scanned) / calls : 0, calls ? double(movable) / calls : 0,
                    calls ? double(filterStatMovDeco()) / calls : 0, calls ? double(kept) / calls : 0);
            std::printf("  dynamic indexes built : %ld\n", cellCacheBuilds());
        }
        if (!prefix.empty()) {
            r.inputs.insert(r.inputs.begin(), prefix.begin(), prefix.end());
        }

        if (r.hasSetup) {
            std::printf("death-gimmick : %d attempt(s) ; Phase 1 (setup) %zu ticks ; carry-over items :",
                        r.attempts, r.setupInputs.size());
            if (r.carryOver.items.empty()) std::printf(" (none)");
            for (auto const& e : r.carryOver.items) std::printf(" %d=%d", e.first, e.second);
            if (!r.carryOver.timers.empty()) {
                std::printf(" ; timers :");
                for (auto const& t : r.carryOver.timers) std::printf(" %d=%.3f", t.id, t.time);
            }
            std::printf(" (attempt %d)\n", r.carryOver.attempts);
        }
        Game replay = prefix.empty() ? g : g0;
        if (r.hasSetup) {
            Game setupReplay = g;
            for (uint8_t b : r.setupInputs) {
                stepTick(setupReplay, b);
                if (setupReplay.died || setupReplay.completed) break;
            }
            CarryOverState const co = captureCarryOver(setupReplay, true);
            std::printf("phase 1 replay : dead=%d (uid %d) complete=%d x=%.1f y=%.1f tick %d\n", setupReplay.died,
                        setupReplay.killerUid, setupReplay.completed, setupReplay.p1.x, setupReplay.p1.y,
                        setupReplay.tick);
            resetGameWithCarryOver(replay, co);
        }
        int const dumpEvery = debugOptions().pathEvery;
        double clrSum = 0.0;
        float clrMin = 1e9f;
        int clrCount = 0;
        int lastPressTick = -1000000;
        int minPressGap = 1 << 30;
        long pressGapSum = 0;
        int pressGapCount = 0;
        uint8_t prevAct = 0;
        for (size_t idx = 0; idx < r.inputs.size(); ++idx) {
            uint8_t const b = r.inputs[idx];
            if (pressesInTick(b, 0, prevAct & 1) + pressesInTick(b, 1, (prevAct >> 1) & 1) > 0) {
                int const t = static_cast<int>(idx);
                if (lastPressTick > -100000) {
                    int const gNow = t - lastPressTick;
                    minPressGap = std::min(minPressGap, gNow);
                    pressGapSum += gNow;
                    ++pressGapCount;
                }
                lastPressTick = t;
            }
            prevAct = b;
            stepTick(replay, b);
            if (opt.humanClicks || opt.centerClicks) {
                if (replay.p1.isShip || replay.p1.isDart || replay.p1.isBird || replay.p1.isSwing) {
                    float const mg = std::min(replay.hazGap, replay.obbGap);
                    if (mg < 1e8f) {
                        clrMin = std::min(clrMin, mg);
                        clrSum += std::max(0.f, mg);
                        ++clrCount;
                    }
                }
            }
            if (dumpEvery > 0 && replay.tick % dumpEvery == 0)
                std::printf("  path tick %d : x=%.1f y=%.1f mode %c%s speed %.2f\n", replay.tick, replay.p1.x,
                            replay.p1.y,
                            replay.p1.isShip     ? 'S'
                            : replay.p1.isBall   ? 'B'
                            : replay.p1.isBird   ? 'U'
                            : replay.p1.isDart   ? 'W'
                            : replay.p1.isRobot  ? 'R'
                            : replay.p1.isSpider ? 'P'
                            : replay.p1.isSwing  ? 'G' : 'C',
                            replay.p1.isUpsideDown ? " (upside down)" : "", replay.p1.playerSpeed);
            if (replay.died || replay.completed) break;
        }
        std::printf("replay : dead=%d (uid %d) complete=%d x=%.1f y=%.1f tick %d\n", replay.died, replay.killerUid,
                    replay.completed, replay.p1.x, replay.p1.y, replay.tick);
        if (opt.humanClicks || opt.centerClicks) {
            std::printf(
                    "human : presses %d ; press gap min %d avg %.1f ; fly clearance min %.2f avg %.2f (n=%d) ; "
                    "robust segs %d moved %d (rec used %d, centered %d) window avg %.2f min %d narrow %d valid %d\n",
                    r.presses, pressGapCount ? minPressGap : 0,
                    pressGapCount ? static_cast<double>(pressGapSum) / pressGapCount : 0.0,
                    clrCount ? clrMin : -1.f, clrCount ? clrSum / clrCount : -1.0, clrCount,
                    r.robustSegments, r.robustMoved, r.robustRecoveryUsed, r.robustRecoveryCentered,
                    r.robustAvgWindow, r.robustMinWindow, r.robustNarrow, r.robustValidated ? 1 : 0);
        }
        if (w.hasRandom || w.tpMulti) {
            uint32_t const startRng = (prefix.empty() ? g : g0).rng;
            unsigned long long draws = 0;
            uint32_t s = startRng;
            constexpr unsigned long long kMaxDrawScan = 1000000ull;
            while (s != replay.rng && draws < kMaxDrawScan) {
                s = Game::rngNext(s);
                ++draws;
            }
            if (draws < kMaxDrawScan)
                std::printf("rng end : 0x%08x (draws=%llu)\n", replay.rng, draws);
            else
                std::printf("rng end : 0x%08x (draws>%llu)\n", replay.rng, kMaxDrawScan);
        }

        if (debugOptions().stats) {
            long scanned;
            long movable;
            long calls;
            long kept;
            filterStats(scanned, movable, calls, kept);
            std::printf(
                    "pre-filter (main thread, after the replay) : %ld calls, %.1f band entries / call, %.1f movables / "
                    "call, %.1f kept / call, %.2f calls / tick\n",
                    calls, calls ? double(scanned) / calls : 0, calls ? double(movable) / calls : 0,
                    calls ? double(kept) / calls : 0, replay.tick ? double(calls) / replay.tick : 0);
        }

        if (!r.success && !replay.died && debugOptions().check) {
            for (int b = 0; b < 2; ++b) {
                Game probe = replay;
                int n = 0;
                while (!probe.died && !probe.completed && n < 240) {
                    stepTick(probe, b != 0);
                    ++n;
                }
                std::printf(
                        "  after the dead end, button %d for %d ticks : dead=%d (uid %d) x=%.1f y=%.1f yv=%.3f mode %c "
                        "ud=%d\n",
                        b, n, probe.died, probe.killerUid, probe.p1.x, probe.p1.y, probe.p1.yVelocity,
                        modeChar(probe.p1), probe.p1.isUpsideDown);
            }
        }
        if (!r.success) {
            float const deadEndX = replay.p1.x;
            for (size_t i = 0; i < w.objs.size(); ++i) {
                auto const& o = w.objs[i];
                if (o.isTouchTrigger() && o.rect.x + o.rect.w + 15.f > deadEndX - 1500.f &&
                    o.rect.x < deadEndX + 60.f) {
                    bool taken = false;
                    if (auto const* st = replay.osFind(static_cast<int>(i))) taken = st->activated;
                    if (!taken) {
                        int const pid = o.singlePTouch ? 0 : replay.p1.uniqueID;
                        taken = replay.triggeredIDs.count(std::make_pair(o.uid, pid)) != 0 ||
                                replay.triggeredIDs.count(std::make_pair(o.uid, replay.p2.uniqueID)) != 0;
                    }
                    std::printf(
                            "touch trigger near the dead end : uid %d id %d x=%.0f y=%.0f (%s) -> --touch %d to aim at "
                            "it\n",
                            o.uid, o.id, o.x, o.y, taken ? "touched" : "not touched", o.uid);
                }
            }
            std::printf("objects around the dead end (x %.0f) :\n", deadEndX);
            for (auto const& o : w.objs)
                if (o.type != Decoration && o.x > deadEndX - 200 && o.x < deadEndX + 150)
                    std::printf("  uid %d id %d type %d x=%.1f y=%.1f rect [%.1f %.1f %.1f %.1f]\n", o.uid, o.id,
                                o.type, o.x, o.y, o.rect.x, o.rect.y, o.rect.w, o.rect.h);
        }
        if (outPath) {
            std::string const pathStr(outPath);
            bool const isJson = pathStr.size() >= 5 && pathStr.compare(pathStr.size() - 5, 5, ".json") == 0;
            if (isJson) {
                std::ofstream file(outPath);
                auto jsonEscape = [](std::string const& s) {
                    std::string out;
                    out.reserve(s.size() + 8);
                    for (unsigned char c : s) {
                        if (c == '"' || c == '\\') {
                            out.push_back('\\');
                            out.push_back(static_cast<char>(c));
                        } else if (c == '\b') out += "\\b";
                        else if (c == '\f') out += "\\f";
                        else if (c == '\n') out += "\\n";
                        else if (c == '\r') out += "\\r";
                        else if (c == '\t') out += "\\t";
                        else if (c < 0x20) {
                            char buf[8];
                            std::snprintf(buf, sizeof buf, "\\u%04x", c);
                            out += buf;
                        } else {
                            out.push_back(static_cast<char>(c));
                        }
                    }
                    return out;
                };
                file << "{\"gameVersion\":2.2091,\"version\":1.0,\"framerate\":" << w.tps
                     << ",\"level\":{\"id\":" << w.levelId << ",\"name\":\"" << jsonEscape(w.levelName) << "\"}"
                     << ",\"seed\":" << static_cast<unsigned long long>(replay.rngSeed)
                     << ",\"ticks\":" << r.inputs.size()
                     << ",\"inputs\":";
                file << gdrInputs(r.inputs);
                if (r.hasSetup) {
                    file << ",\"setup\":{\"ticks\":" << r.setupInputs.size() << ",\"inputs\":";
                    file << gdrInputs(r.setupInputs);
                    file << ",\"carryOver\":{\"attempts\":" << r.carryOver.attempts << ",\"items\":[";
                    for (size_t k = 0; k < r.carryOver.items.size(); ++k) {
                        if (k) file << ",";
                        file << "[" << r.carryOver.items[k].first << "," << r.carryOver.items[k].second << "]";
                    }
                    file << "]}}";
                }
                file << "}\n";
            } else {
                std::ofstream file(outPath);
                file << routeText(r.inputs);
                file << "\n";
                if (r.hasSetup) {
                    std::ofstream sfile(pathStr + ".setup");
                    sfile << routeText(r.setupInputs);
                    sfile << "\n";
                }
            }
        }
        if (!renderOpt.imagePath.empty() || !renderOpt.videoPath.empty()) {
            Game renderStart = prefix.empty() ? g : g0;
            if (r.hasSetup) resetGameWithCarryOver(renderStart, r.carryOver);
            if (!renderOpt.imagePath.empty()) ap::render::renderImage(renderStart, r.inputs, renderOpt);
            if (!renderOpt.videoPath.empty()) ap::render::renderVideo(renderStart, r.inputs, renderOpt);
        }
        return r.success ? 0 : 1;
    }

    // effect object (orb, portal...) for the synthetic levels, id is the GD object id
    Obj makeEffect(int uid, int id, int type, float x, float y, float width, float height) {
        Obj o = makeBlock(uid, x, y, type, width, height);
        o.id = id;
        o.cls = 1;
        return o;
    }

    // "apsim synthcore": checks dash, spider, dual and 2 player mode on handmade levels; returns the number of
    // failed checks
    int cmdSynthCore() {
        int failures = 0;
        auto check = [&](bool ok, char const* what) {
            std::printf("  [%s] %s\n", ok ? "ok" : "FAILED", what);
            if (!ok) ++failures;
        };

        {
            World w;
            w.levelName = "synthdash";
            w.length = 3000;
            w.maxGameplayY = 2400;
            w.startX = 0;
            w.startY = 105;
            Obj ring = makeEffect(1, 1704, DashRing, 450, 105, 30, 30);
            ring.rot = -45.f;
            w.trigMut(ring).dashSpeed = 1.f;
            w.objs.push_back(ring);
            w.build();
            Game g;
            setupGame(g, w);
            while (!g.died && g.p1.x < 420) stepTick(g, false);
            int held = 0;
            float x0 = 0;
            float y0 = 0;
            while (!g.died && !g.p1.isDashing && held < 60) {
                stepTick(g, true);
                ++held;
            }
            check(g.p1.isDashing, "dash : the held orb starts the dash");
            x0 = g.p1.x;
            y0 = g.p1.y;
            for (int i = 0; i < 40; ++i) stepTick(g, true);
            float const dx = g.p1.x - x0;
            float const dy = g.p1.y - y0;
            std::printf("    dash 45° : dx=%.3f dy=%.3f yv=%.3f angle=%.1f\n", dx, dy, g.p1.yVelocity, g.p1.dashAngle);
            check(std::fabs(dx - dy) < 0.01f && dx > 10.f, "dash : 45 degree path (dy = dx)");
            check(g.p1.yVelocity == 0.0, "dash : no vertical speed during the dash");
            stepTick(g, false);
            check(!g.p1.isDashing, "dash : the release stops the dash");
            float const yTop = g.p1.y;
            for (int i = 0; i < 30; ++i) stepTick(g, false);
            check(g.p1.y < yTop, "dash : the player falls afterwards");
        }

        {
            World w;
            w.levelName = "synthspider";
            w.length = 3000;
            w.maxGameplayY = 2400;
            w.startX = 0;
            w.startY = 105;
            w.objs.push_back(makeEffect(1, 1331, SpiderPortal, 300, 150, 30, 90));
            int uid = 10;
            for (int i = 0; i < 40; ++i) w.objs.push_back(makeBlock(uid++, 15.f + 30.f * i, 255.f));
            w.build();
            Game g;
            setupGame(g, w);
            while (!g.died && g.p1.x < 450) stepTick(g, false);
            check(g.p1.isSpider && g.p1.isOnGround, "spider : spider mode on, on the ground");
            stepTick(g, true);
            std::printf("    after the press : y=%.3f ud=%d yv=%.3f\n", g.p1.y, g.p1.isUpsideDown, g.p1.yVelocity);
            check(std::fabs(g.p1.y - 226.5f) < 0.01f && g.p1.isUpsideDown, "spider : teleported to the ceiling (y 226.5, gravity flipped)");
            for (int i = 0; i < 20; ++i) stepTick(g, false);
            check(std::fabs(g.p1.y - 226.5f) < 0.01f && !g.died, "spider : stays on the ceiling");
            stepTick(g, true);
            std::printf("    second press : y=%.3f ud=%d\n", g.p1.y, g.p1.isUpsideDown);
            check(std::fabs(g.p1.y - 103.5f) < 0.01f && !g.p1.isUpsideDown, "spider : back on the ground");
            for (int i = 0; i < 60; ++i) stepTick(g, false);
            check(!g.died && std::fabs(g.p1.y - 103.5f) < 0.01f, "spider : stable on the ground");
        }

        {
            World w;
            w.levelName = "synthdual";
            w.length = 3000;
            w.maxGameplayY = 2400;
            w.startX = 0;
            w.startY = 105;
            w.objs.push_back(makeEffect(1, 286, DualPortal, 300, 150, 30, 90));
            w.objs.push_back(makeEffect(2, 287, SoloPortal, 1200, 150, 30, 90));
            int uid = 10;
            for (int i = 0; i < 60; ++i) w.objs.push_back(makeBlock(uid++, 15.f + 30.f * i, 255.f));
            w.build();
            Game g;
            setupGame(g, w);
            while (!g.died && g.p1.x < 330) stepTick(g, false);
            check(g.isDualMode, "dual : portal taken, dual mode");
            std::printf("    p1 : x=%.3f y=%.3f yv=%.3f ; p2 : x=%.3f y=%.3f ud=%d yv=%.3f (tick %d)\n", g.p1.x, g.p1.y,
                        g.p1.yVelocity, g.p2.x, g.p2.y, g.p2.isUpsideDown, g.p2.yVelocity, g.tick);
            check(g.p2.isUpsideDown && std::fabs(g.p2.x - g.p1.x) < 0.01f, "dual : p2 copied from p1, gravity flipped");
            while (!g.died && g.p1.x < 600) stepTick(g, false);
            std::printf("    p1 y=%.3f p2 y=%.3f (expected 105 / 225) dead=%d\n", g.p1.y, g.p2.y, g.died);
            check(!g.died && std::fabs(g.p1.y - 105.f) < 0.01f && std::fabs(g.p2.y - 225.f) < 0.01f, "dual : p1 on the ground, p2 on the ceiling");
            stepTick(g, true);
            check(g.p1.yVelocity > 5 && g.p2.yVelocity < -5, "dual : one press makes both jump (p2 downward)");
            for (int i = 0; i < 150 && !g.died; ++i) stepTick(g, false);
            check(!g.died && g.p1.isOnGround && g.p2.isOnGround, "dual : both land again");
            while (!g.died && g.p1.x < 1300) stepTick(g, false);
            check(!g.died && !g.isDualMode, "dual : solo portal taken, single mode");
            for (int i = 0; i < 120 && !g.died; ++i) stepTick(g, false);
            check(!g.died, "dual : stable after the solo portal");
        }

        {
            World w;
            w.levelName = "synth2p";
            w.length = 3000;
            w.maxGameplayY = 2400;
            w.startX = 0;
            w.startY = 105;
            w.twoPlayer = true;
            w.objs.push_back(makeEffect(1, 286, DualPortal, 300, 150, 30, 90));
            int uid = 10;
            for (int i = 0; i < 90; ++i) w.objs.push_back(makeBlock(uid++, 15.f + 30.f * i, 255.f));
            Obj spikeLow = makeBlock(uid++, 900.f, 105.f, Hazard, 6.f, 12.f);
            Obj spikeHigh = makeBlock(uid++, 1500.f, 225.f, Hazard, 6.f, 12.f);
            w.objs.push_back(spikeLow);
            w.objs.push_back(spikeHigh);
            w.build();
            Game g;
            setupGame(g, w);
            stepTick(g, 2);
            check(!g.p1.holdingJump && g.p1.yVelocity <= 0.0, "2 players : outside dual, the player 2 button does nothing");
            stepTick(g, 0);
            while (!g.died && g.p1.x < 600) stepTick(g, 0);
            check(g.isDualMode && !g.died, "2 players : dual");
            stepTick(g, 2);
            check(std::fabs(g.p1.yVelocity) < 0.01 && g.p2.yVelocity < -5, "2 players : button 2 -> only p2 jumps");
            for (int i = 0; i < 150 && !g.died; ++i) stepTick(g, 0);
            stepTick(g, 1);
            check(g.p1.yVelocity > 5 && std::fabs(g.p2.yVelocity) < 0.01, "2 players : button 1 -> only p1 jumps");
            {
                Game test;
                setupGame(test, w);
                while (!test.died && !test.completed) stepTick(test, 0);
                std::printf("    without press : dead=%d killer %d x=%.1f p2 y=%.1f\n", test.died, test.killerUid,
                            test.p1.x, test.p2.y);
            }
            {
                Game test;
                setupGame(test, w);
                while (!test.died && !test.completed) {
                    stepTick(test, (test.p1.x > 840 && test.p1.x < 850) ? 1 : 0);
                }
                std::printf("    one p1 jump : dead=%d killer %d x=%.1f p2 y=%.1f complete=%d\n", test.died,
                            test.killerUid, test.p1.x, test.p2.y, test.completed);
            }
            SearchOptions opt;
            opt.threads = 1;
            opt.horizonTicks = 0;
            Game start;
            setupGame(start, w);
            SearchResult r = searchPath(start, opt);
            int p1Presses = 0;
            int p2Presses = 0;
            uint8_t prev = 0;
            for (uint8_t b : r.inputs) {
                p1Presses += pressesInTick(b, 0, prev & 1);
                p2Presses += pressesInTick(b, 1, (prev >> 1) & 1);
                prev = b;
            }
            std::printf("    2 player search : %s, %zu ticks, presses p1 %d p2 %d\n", r.success ? "OK" : r.why.c_str(),
                        r.inputs.size(), p1Presses, p2Presses);
            {
                Game test;
                setupGame(test, w);
                for (uint8_t b : r.inputs) {
                    stepTick(test, b);
                    if (test.died) break;
                }
                int actionCount[4] = {0, 0, 0, 0};
                for (uint8_t b : r.inputs) ++actionCount[b & 3];
                std::printf("    replay : dead=%d complete=%d ; actions 0:%d 1:%d 2:%d 3:%d ; dual=%d p2 y=%.1f\n",
                            test.died, test.completed, actionCount[0], actionCount[1], actionCount[2], actionCount[3],
                            test.isDualMode, test.p2.y);
            }
            check(r.success, "2 players : the search finds a path (p2 copies the state of p1 when dual starts)");
        }
        return failures;
    }

    // "apsim synthmove": a platform rising under the player and a falling spike, moved by a timeline; returns the
    // number of failed checks
    int cmdSynthMove() {
        Checks check;
        World w;
        w.levelName = "synthmove";
        w.maxGameplayY = 2400;
        w.startX = 0;
        w.startY = 105;
        w.length = 3000;
        for (int i = 0; i < 3; ++i) w.objs.push_back(makeBlock(10 + i, 615.f + 30.f * i, 75.f));
        {
            Obj spike = makeBlock(50, 1500.f, 300.f, Hazard, 6, 12);
            spike.id = 8;
            w.objs.push_back(spike);
        }
        w.build();
        std::vector<TimelineEvent> events;
        for (int t = 480; t <= 660; ++t)
            for (int i = 0; i < 3; ++i)
                events.push_back(TimelineEvent{t, 10 + i, 615.f + 30.f * i, 75.f + 0.5f * static_cast<float>(t - 480),
                                               0.f, 615.f + 30.f * i, 75.f + 0.5f * static_cast<float>(t - 480), 0});
        for (int t = 1000; t <= 1100; ++t)
            events.push_back(TimelineEvent{t, 50, 1500.f, 300.f - 1.65f * static_cast<float>(t - 1000), 0.f, 1500.f,
                                           300.f - 1.65f * static_cast<float>(t - 1000), 0});
        Timeline tl;
        tl.build(events, w);
        w.attach(&tl);
        std::printf("timeline : %zu objects, columns %zu\n", tl.objs.size(), tl.byColumn.size());
        Game g;
        setupGame(g, w);
        float maxY = 0;
        int landedTick = -1;
        while (!g.died && g.p1.x < 800 && g.tick < 2000) {
            stepTick(g, false);
            if (g.p1.lastGroundObject >= 10 && g.p1.lastGroundObject <= 12 && landedTick < 0) landedTick = g.tick;
            maxY = std::max(maxY, g.p1.y);
        }
        std::printf(
                "platform : landed at tick %d, max y %.2f (expected ~ 105+90 = 195 if carried), x=%.1f y=%.1f "
                "dead=%d\n",
                landedTick, maxY, g.p1.x, g.p1.y, g.died);
        check(landedTick == 451 && !g.died, "timeline : lands on the moving platform (tick 451)");
        Game g2;
        setupGame(g2, w);
        while (!g2.died && g2.p1.x < 1600 && g2.tick < 3000) stepTick(g2, false);
        std::printf("moving spike (stops at y=135) : dead=%d x=%.1f tick=%d (expected : alive)\n", g2.died, g2.p1.x,
                    g2.tick);
        check(!g2.died, "timeline : a spike that stops above the player does not kill");

        std::vector<TimelineEvent> events2 = events;
        for (int t = 1100; t <= 1130; ++t)
            events2.push_back(TimelineEvent{t, 50, 1500.f, 135.f - 0.5f * static_cast<float>(t - 1100), 0.f, 1500.f,
                                            135.f - 0.5f * static_cast<float>(t - 1100), 0});
        Timeline tl2;
        tl2.build(events2, w);
        w.attach(&tl2);
        Game g3;
        setupGame(g3, w);
        while (!g3.died && g3.p1.x < 1600 && g3.tick < 3000) stepTick(g3, false);
        std::printf(
                "moving spike (goes down to y=120) : dead=%d (uid %d) x=%.1f tick=%d (expected : killed by uid 50)\n",
                g3.died, g3.killerUid, g3.p1.x, g3.tick);
        check(g3.died && g3.killerUid == 50, "timeline : a spike that comes down onto the player kills");

        std::vector<TimelineEvent> events3 = events2;
        events3.push_back(TimelineEvent{0, 50, 1500.f, 300.f, 0.f, 1500.f, 300.f, 1});
        for (auto& e : events3)
            if (e.uid == 50 && e.tick > 0) e.flags = 1;
        Timeline tl3;
        tl3.build(events3, w);
        w.attach(&tl3);
        Game g4;
        setupGame(g4, w);
        while (!g4.died && g4.p1.x < 1600 && g4.tick < 3000) stepTick(g4, false);
        std::printf("spike turned off : dead=%d (expected : alive)\n", g4.died);
        check(!g4.died, "timeline : a spike turned off does not kill");
        return check.failures;
    }

    // slope object, dir is the game's m_slopeDirection (0 to 7), hazard = killing slope
    Obj makeSlope(int uid, float x, float y, float width, float height, int dir, bool uphill, bool hazard = false) {
        Obj o = makeBlock(uid, x, y, Slope, width, height);
        o.id = 289;
        o.slopeDir = dir;
        o.slopeUphill = uphill;
        o.slopeHazard = hazard;
        return o;
    }

    // "apsim synthslope": behaviour on slopes (up, down, hazard, ship, ceiling); prints the player state tick by tick
    // when verbose; returns the number of failed checks
    int cmdSynthSlope(bool verbose) {
        Checks check;
        World w;
        w.levelName = "synthslope";
        w.maxGameplayY = 2400;
        w.startX = 0;
        w.startY = 105;
        w.length = 4000;
        w.objs.push_back(makeSlope(1, 615, 105, 30, 30, 0, true));
        w.objs.push_back(makeBlock(2, 645, 105));
        w.objs.push_back(makeBlock(3, 1215, 135));
        w.objs.push_back(makeBlock(4, 1245, 135));
        w.objs.push_back(makeSlope(5, 1290, 135, 60, 30, 2, false));
        w.objs.push_back(makeSlope(7, 2415, 165, 30, 30, 1, false));
        w.objs.push_back(makeSlope(6, 1815, 105, 30, 30, 0, true, true));
        w.build();

        Game g;
        setupGame(g, w);
        float maxY = 0;
        int onSlopeTicks = 0;
        int firstOn = -1;
        double exitYv = 0;
        int exitTick = -1;
        while (!g.died && g.p1.x < 760 && g.tick < 2000) {
            stepTick(g, false);
            if (g.p1.isOnSlope) {
                ++onSlopeTicks;
                if (firstOn < 0) firstOn = g.tick;
            }
            if (!g.p1.isOnSlope && g.p1.wasOnSlope && exitTick < 0) {
                exitTick = g.tick;
                exitYv = g.p1.yVelocity;
            }
            maxY = std::max(maxY, g.p1.y);
            if (verbose && g.tick < 400 && (g.tick % 4 == 0) && g.p1.x > 560 && g.p1.x < 700)
                std::printf(
                        "  t=%d x=%.2f y=%.2f yv=%.3f onSlope=%d was=%d rot=%.1f slopeVel=%.3f slopeRot=%.3f "
                        "ground=%d\n",
                        g.tick, g.p1.x, g.p1.y, g.p1.yVelocity, g.p1.isOnSlope, g.p1.wasOnSlope, g.p1.rotation,
                        g.p1.slopeVelocity, g.p1.slopeRotation, g.p1.isOnGround);
        }
        std::printf(
                "uphill : first tick on the slope %d, %d ticks on the slope, exit tick %d yv=%.3f, max y %.2f, end "
                "x=%.1f y=%.1f dead=%d\n",
                firstOn, onSlopeTicks, exitTick, exitYv, maxY, g.p1.x, g.p1.y, g.died);
        check(!g.died && firstOn == 458 && onSlopeTicks == 24, "slope : runs up a slope (24 ticks on it)");

        Game g2;
        setupGame(g2, w);
        g2.p1.x = 1180;
        g2.p1.lastX = 1180;
        g2.p1.y = 165;
        g2.p1.lastY = 165;
        onSlopeTicks = 0;
        firstOn = -1;
        exitTick = -1;
        float minY = 1000;
        while (!g2.died && g2.p1.x < 1400 && g2.tick < 2000) {
            g_trace = false;
            stepTick(g2, false);
            g_trace = false;
            if (g2.p1.isOnSlope) {
                ++onSlopeTicks;
                if (firstOn < 0) firstOn = g2.tick;
            }
            if (!g2.p1.isOnSlope && g2.p1.wasOnSlope && exitTick < 0) {
                exitTick = g2.tick;
                exitYv = g2.p1.yVelocity;
            }
            if (verbose && g2.p1.x > 1250 && g2.p1.x < 1340 && g2.tick % 3 == 0)
                std::printf("  t=%d x=%.2f y=%.2f yv=%.3f onSlope=%d was=%d rot=%.1f slopeVel=%.3f ground=%d\n",
                            g2.tick, g2.p1.x, g2.p1.y, g2.p1.yVelocity, g2.p1.isOnSlope, g2.p1.wasOnSlope,
                            g2.p1.rotation, g2.p1.slopeVelocity, g2.p1.isOnGround);
            minY = std::min(minY, g2.p1.y);
        }
        std::printf(
                "downhill : first tick on the slope %d, %d ticks on the slope, exit tick %d yv=%.3f, end x=%.1f y=%.1f "
                "dead=%d\n",
                firstOn, onSlopeTicks, exitTick, exitYv, g2.p1.x, g2.p1.y, g2.died);
        check(!g2.died && onSlopeTicks == 15 && near(g2.p1.y, 105.0), "slope : runs down a slope to the ground");

        {
            World noSlope = w;
            noSlope.timeline = nullptr;
            noSlope.objs.erase(
                    std::remove_if(noSlope.objs.begin(), noSlope.objs.end(), [](Obj const& o) { return o.uid == 5; }),
                    noSlope.objs.end());
            noSlope.build();
            Game g5;
            setupGame(g5, noSlope);
            g5.p1.x = 1180;
            g5.p1.lastX = 1180;
            g5.p1.y = 165;
            g5.p1.lastY = 165;
            while (!g5.died && g5.p1.x < 1400 && g5.tick < 2000) {
                stepTick(g5, false);
                if (verbose && g5.p1.x > 1250 && g5.p1.x < 1300 && g5.tick % 3 == 0)
                    std::printf("  (no slope) t=%d x=%.2f y=%.2f yv=%.3f ground=%d ground2=%d\n", g5.tick, g5.p1.x,
                                g5.p1.y, g5.p1.yVelocity, g5.p1.isOnGround, g5.p1.isOnGround2);
            }
        }

        Game g3;
        setupGame(g3, w);
        g3.p1.x = 1700;
        g3.p1.lastX = 1700;
        while (!g3.died && g3.p1.x < 1900 && g3.tick < 2000) stepTick(g3, false);
        std::printf("slope-spike : dead=%d (uid %d, expected 6) x=%.1f\n", g3.died, g3.killerUid, g3.p1.x);
        check(g3.died && g3.killerUid == 6, "slope : a hazard slope kills");

        World shipWorld = w;
        shipWorld.timeline = nullptr;
        shipWorld.startMode = 1;
        shipWorld.build();
        Game g4;
        setupGame(g4, shipWorld);
        g4.p1.x = 400;
        g4.p1.lastX = 400;
        g4.p1.y = 130;
        g4.p1.lastY = 130;
        int shipSlope = -1;
        while (!g4.died && g4.p1.x < 760 && g4.tick < 2000) {
            stepTick(g4, false);
            if (g4.p1.isOnSlope && shipSlope < 0) shipSlope = g4.tick;
            if (verbose && g4.p1.x > 585 && g4.p1.x < 680 && g4.tick % 3 == 0)
                std::printf("  t=%d x=%.2f y=%.2f yv=%.3f onSlope=%d colSlope=%d rot=%.1f ground=%d\n", g4.tick,
                            g4.p1.x, g4.p1.y, g4.p1.yVelocity, g4.p1.isOnSlope, g4.p1.isCollidingWithSlope,
                            g4.p1.rotation, g4.p1.isOnGround);
        }
        std::printf("ship : first slope contact tick %d, ", shipSlope);
        std::printf("ship : end x=%.1f y=%.1f dead=%d (uid %d)\n", g4.p1.x, g4.p1.y, g4.died, g4.killerUid);
        check(!g4.died && shipSlope == 150, "slope : a ship slides up a slope");

        Game g6;
        setupGame(g6, w);
        g6.p1.x = 2200;
        g6.p1.lastX = 2200;
        bool jumped = false;
        float maxY6 = 0;
        int hitTick = -1;
        while (!g6.died && g6.p1.x < 2600 && g6.tick < 2000) {
            bool press = false;
            if (!jumped && g6.p1.x >= 2330) {
                press = true;
                jumped = true;
            }
            stepTick(g6, press);
            maxY6 = std::max(maxY6, g6.p1.y);
            if (verbose && g6.p1.x > 2380 && g6.p1.x < 2450 && g6.tick % 2 == 0)
                std::printf("  t=%d x=%.2f y=%.2f yv=%.3f onSlope=%d udSlope=%d ground=%d\n", g6.tick, g6.p1.x, g6.p1.y,
                            g6.p1.yVelocity, g6.p1.isOnSlope, g6.p1.maybeUpsideDownSlope, g6.p1.isOnGround);
            if (g6.p1.isOnSlope && hitTick < 0) hitTick = g6.tick;
        }
        std::printf(
                "ceiling slope : contact tick %d, max y %.2f (the underside of the slope is between 150 and 180), end "
                "x=%.1f dead=%d (uid %d)\n",
                hitTick, maxY6, g6.p1.x, g6.died, g6.killerUid);
        check(g6.died && g6.killerUid == 7 && maxY6 < 180.f, "slope : a jump into the underside of a slope dies on it");
        return check.failures;
    }

    // "apsim replay": plays a macro and prints the player state on the chosen ticks
    int cmdReplay(int argc, char** argv) {
        if (argc < 4) {
            std::fprintf(stderr, "usage: apsim replay <level.objects.jsonl> <macro.txt> [--rec recording.jsonl] [--from T] [--to T] [--then 0|1 N] [--trace T] [--noclip] [--seed N [--seed-mode tick|reset]]\n");
            return 2;
        }
        ap::render::MacroSeed seed;
        if (!parseMacroSeed(argc, argv, seed)) return 2;
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        std::string const macroPath(argv[3]);
        std::vector<uint8_t> plan;
        std::vector<uint8_t> setupPlan;
        bool hasSetup = false;
        if (macroPath.size() >= 5 && macroPath.compare(macroPath.size() - 5, 5, ".json") == 0) {
            std::ifstream mf(macroPath);
            std::string jsonText((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
            ap::jsonl::Value root;
            if (!ap::jsonl::Parser(jsonText).parse(root) || root.kind != ap::jsonl::Value::Object) {
                std::fprintf(stderr, "macro : invalid JSON\n");
                return 1;
            }
            if (auto const* setup = root.get("setup"); setup && setup->kind == ap::jsonl::Value::Object) {
                hasSetup = true;
                setupPlan = routeOfGdr(setup->get("inputs"), setup->intOr("ticks", 0));
            }
            plan = routeOfGdr(root.get("inputs"), root.intOr("ticks", 0));
            if (plan.size() < 24000) plan.resize(24000, plan.empty() ? 0 : plan.back() & 3);
        } else {
            std::ifstream macroFile(macroPath);
            std::string firstLine;
            std::getline(macroFile, firstLine);
            if (firstLine.rfind("# setup ", 0) == 0) {
                hasSetup = true;
                setupPlan = parseRoute(std::string_view(firstLine).substr(8));
                std::string line;
                std::getline(macroFile, line);
                plan = parseRoute(line);
            } else {
                plan = parseRoute(firstLine);
                if (std::ifstream(macroPath + ".setup").good()) {
                    hasSetup = true;
                    setupPlan = readRoute(macroPath + ".setup");
                }
            }
        }
        int from = 0;
        int to = 1 << 30;
        int thenBtn = -1;
        int thenN = 0;
        int traceTick = -1;
        Recording rec;
        Timeline tl;
        int legacyCadence = 0;
        double tpsArg = -1.0;
        ap::render::RenderOptions renderOpt;
        for (int i = 4; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--rec") && i + 1 < argc) {
                if (!loadRecording(argv[++i], rec, &err)) {
                    std::fprintf(stderr, "recording : %s\n", err.c_str());
                    return 1;
                }
                timelineFromRecording(rec, w, tl, 1);
            } else if (!std::strcmp(argv[i], "--cadence") && i + 1 < argc)
                legacyCadence = std::max(1, std::atoi(argv[++i]));
            else if (!std::strcmp(argv[i], "--tps") && i + 1 < argc)
                tpsArg = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--from") && i + 1 < argc)
                from = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--to") && i + 1 < argc)
                to = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--then") && i + 2 < argc) {
                thenBtn = std::atoi(argv[++i]);
                thenN = std::atoi(argv[++i]);
            } else if (!std::strcmp(argv[i], "--trace") && i + 1 < argc)
                traceTick = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--render-image") && i + 1 < argc)
                renderOpt.imagePath = argv[++i];
            else if (!std::strcmp(argv[i], "--render-video") && i + 1 < argc)
                renderOpt.videoPath = argv[++i];
            else if (!std::strcmp(argv[i], "--render-from") && i + 1 < argc)
                ap::render::parseBound(argv[++i], renderOpt.fromPct, renderOpt.fromTick);
            else if (!std::strcmp(argv[i], "--render-to") && i + 1 < argc)
                ap::render::parseBound(argv[++i], renderOpt.toPct, renderOpt.toTick);
            else if (!std::strcmp(argv[i], "--render-width") && i + 1 < argc)
                renderOpt.width = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--render-height") && i + 1 < argc)
                renderOpt.height = std::atoi(argv[++i]);
            else if ((!std::strcmp(argv[i], "--render-res") || !std::strcmp(argv[i], "--render-resolution")) && i + 1 < argc)
                ap::render::parseResolution(argv[++i], renderOpt);
            else if ((!std::strcmp(argv[i], "--render-ppb") || !std::strcmp(argv[i], "--render-px-per-block")) && i + 1 < argc)
                renderOpt.pxPerBlock = std::atof(argv[++i]);
            else if ((!std::strcmp(argv[i], "--render-ppc") || !std::strcmp(argv[i], "--render-px-per-coord")) && i + 1 < argc)
                renderOpt.pxPerCoord = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--render-split") || !std::strcmp(argv[i], "--render-image-split"))
                renderOpt.splitImage = true;
            else if (!std::strcmp(argv[i], "--render-no-split"))
                renderOpt.splitImage = false;
            else if ((!std::strcmp(argv[i], "--render-ghost-freq") || !std::strcmp(argv[i], "--render-ghost-every")) && i + 1 < argc)
                renderOpt.ghostFreq = std::max(1, std::atoi(argv[++i]));
            else if (!std::strcmp(argv[i], "--render-hitbox-trail")) {
                renderOpt.hitboxTrail = true;
                if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                    renderOpt.hitboxTrailFreq = std::max(1, std::atoi(argv[++i]));
            } else if (!std::strcmp(argv[i], "--render-no-hitbox-trail"))
                renderOpt.hitboxTrail = false;
            else if ((!std::strcmp(argv[i], "--render-hitbox-trail-freq") || !std::strcmp(argv[i], "--render-trail-freq")) && i + 1 < argc) {
                renderOpt.hitboxTrail = true;
                renderOpt.hitboxTrailFreq = std::max(1, std::atoi(argv[++i]));
            } else if ((!std::strcmp(argv[i], "--render-hitbox-trail-interval") || !std::strcmp(argv[i], "--render-trail-interval")) && i + 1 < argc) {
                renderOpt.hitboxTrail = true;
                renderOpt.hitboxTrailInterval = std::max(0.001, std::atof(argv[++i]));
            } else if ((!std::strcmp(argv[i], "--render-player-thickness") || !std::strcmp(argv[i], "--render-hitbox-thickness") || !std::strcmp(argv[i], "--render-player-hitbox-thickness")) && i + 1 < argc)
                renderOpt.playerHitboxThickness = std::max(0.5, std::atof(argv[++i]));
            else if (!std::strcmp(argv[i], "--render-fps") && i + 1 < argc)
                renderOpt.fps = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--render-speed") && i + 1 < argc)
                renderOpt.speed = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--render-zoom") && i + 1 < argc)
                renderOpt.zoom = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--render-no-hitboxes"))
                renderOpt.showHitboxes = false;
            else if (!std::strcmp(argv[i], "--render-no-objects"))
                renderOpt.showObjects = false;
            else if (!std::strcmp(argv[i], "--render-no-trail"))
                renderOpt.showTrail = false;
            else if (!std::strcmp(argv[i], "--render-no-inputs"))
                renderOpt.showInputs = false;
            else if (!std::strcmp(argv[i], "--render-no-hud"))
                renderOpt.showHud = false;
            else if (!std::strcmp(argv[i], "--render-no-ghosts"))
                renderOpt.showMovingGhosts = false;
        }
        applyModFrames(w, legacyCadence);
        if (tpsArg > 0.0) w.setTps(tpsArg);
        Game g;
        setupGame(g, w);
        if (hasFlag(argc, argv, "--noclip")) g.noclip = true;
        seed.afterReset(g);
        renderOpt.seed = seed;
        Game renderStart = g;
        if (hasSetup) {
            Game gSetup;
            setupGame(gSetup, w);
            seed.afterReset(gSetup);
            size_t si = 0;
            for (; si < setupPlan.size() && !gSetup.died && !gSetup.completed; ++si) {
                seed.beforeTick(gSetup);
                stepTick(gSetup, setupPlan[si]);
            }
            CarryOverState const co = captureCarryOver(gSetup, true);
            std::printf("setup replay : tick %zu dead=%d (uid %d) complete=%d ; carry-over items :", si,
                        gSetup.died, gSetup.killerUid, gSetup.completed);
            if (co.items.empty()) std::printf(" (none)");
            for (auto const& e : co.items) std::printf(" %d=%d", e.first, e.second);
            if (!co.timers.empty()) {
                std::printf(" ; timers :");
                for (auto const& t : co.timers) std::printf(" %d=%.3f", t.id, t.time);
            }
            std::printf(" (attempt %d)\n", co.attempts);
            resetGameWithCarryOver(g, co);
            seed.afterReset(g);
            renderStart = g;
        }
        auto show = [&](int t, uint8_t b) {
            std::printf(
                    "t=%d b=%d x=%.3f y=%.3f yv=%.4f mode=%c size=%.1f ud=%d ground=%d slope=%d rot=%.1f speed=%.1f "
                    "dual=%d minY=%.1f maxY=%.1f cam=%.1f,%.1f z=%.3f st=%d%d off=%d unc=%.1f gap=%.2f amb=%d free=%d "
                    "p2=%.1f,%.1f,%c\n",
                    t, b ? 1 : 0, g.p1.x, g.p1.y, g.p1.yVelocity, modeChar(g.p1), g.p1.vehicleSize, g.p1.isUpsideDown,
                    g.p1.isOnGround, g.p1.isOnSlope, g.p1.rotation, g.p1.playerSpeed, g.isDualMode, getMinPortalY(g),
                    getMaxPortalY(g), g.cam.px, g.cam.py, g.cameraZoom, g.cam.st[0] != 0.f, g.cam.st[1] != 0.f,
                    cameraOffscreen(g, g.p1, 0.f), g.p1.rotUncertain ? g.p1.rotUnc : 0.f,
                    g.obbGap < 1e8f ? g.obbGap : -1.f, g.rotAmb ? 1 : 0, g.isFreeMode ? 1 : 0, g.p2.x, g.p2.y,
                    modeChar(g.p2));
            static int watchIdx = -2;
            if (watchIdx == -2) {
                watchIdx = -1;
                if (char const* env = std::getenv("APSIM_WATCH")) {
                    int const uid = std::atoi(env);
                    for (size_t k = 0; k < g.world->objs.size(); ++k)
                        if (g.world->objs[k].uid == uid) watchIdx = static_cast<int>(k);
                }
            }
            static int hashEvery = std::getenv("APSIM_HASHEVERY") ? std::atoi(std::getenv("APSIM_HASHEVERY")) : 0;
            if (hashEvery > 0 && t % hashEvery == 0 && g.trig.on) {
                TrigHeavy const& H = g.trig.r();
                std::printf("  hash t=%d heavy %016llx dyn %016llx x %.3f y %.3f cd %d | cmds %zu spawnQ %zu timers %zu tev %zu "
                            "advs %zu drots %zu areas %zu/%zu/%zu counts %zu coll %zu touch %zu seqs %zu motion %d\n",
                            t, static_cast<unsigned long long>(trigHeavyHash(H)),
                            static_cast<unsigned long long>(g.trig.d ? trigDynHash(*g.trig.d) : 0ull), g.p1.x, g.p1.y,
                            g.p1.controlsDisabled ? 1 : 0, H.M().cmds.size(), H.spawnQueue.size(), H.timers.size(),
                            H.timeEvents.size(), H.M().advs.size(), H.M().drots.size(), H.areas[0].size(), H.areas[1].size(),
                            H.areas[2].size(), H.counts.size(), H.collisions.size(), H.touches.size(), H.seqs.size(),
                            H.anyMotion ? 1 : 0);
                for (TouchAction const& a : H.touches)
                    std::printf("    touch uid %d group %d control %d toggle %d pmode %d hold %d dual %d stopped %d paused %d\n", a.uid, a.group, a.control, a.toggleMode, a.playerMode, a.hold ? 1 : 0, a.dual ? 1 : 0, a.stopped ? 1 : 0, a.paused ? 1 : 0);
            }
            if (watchIdx >= 0) {
                GObj const o = g.obj(watchIdx);
                Rect const r = o.getObjectRect();
                std::printf("  watch t=%d x=%.1f y=%.1f w=%.1f h=%.1f%s\n", t, r.x, r.y, r.w, r.h, o.disabled() ? " disabled" : "");
            }
        };
        int halfTick = -1;
        for (int a = 4; a < argc; ++a)
            if (!std::strcmp(argv[a], "--half") && a + 1 < argc) halfTick = std::atoi(argv[++a]);
        size_t i = 0;
        for (; i < plan.size() && !g.died && !g.completed; ++i) {
            uint8_t const b = plan[i];
            g_trace = (static_cast<int>(i) == traceTick);
            seed.beforeTick(g);
            if (static_cast<int>(i) == halfTick) {
                uint8_t const prev =
                        static_cast<uint8_t>(i > 0 ? plan[i - 1] & 3 : 0);
                float const halfDt = w.stepScaleF() * 0.5f;
                stepTickDt(g, prev, halfDt, true);
                stepTickDt(g, b, halfDt, true);
            } else {
                stepTick(g, b);
            }
            g_trace = false;
            if (static_cast<int>(i) >= from && static_cast<int>(i) <= to) show(static_cast<int>(i), b);
        }
        std::printf("end of the macro : tick %zu dead=%d (uid %d) complete=%d x=%.2f y=%.2f\n", i, g.died, g.killerUid,
                    g.completed, g.p1.x, g.p1.y);

        if (char const* itemEnv = std::getenv("APSIM_ITEM"))
            std::printf("item %d = %d\n", std::atoi(itemEnv), trigItemValue(g, std::atoi(itemEnv)));
        if (char const* actEnv = std::getenv("APSIM_ACT"))
            if (int const idx = w.indexOfUid(std::atoi(actEnv)); idx >= 0)
                std::printf("activated %d = %d\n", std::atoi(actEnv), trigActivatedBit(g, idx) ? 1 : 0);
                
        if (thenBtn >= 0) {
            for (int k = 0; k < thenN && !g.died && !g.completed; ++k) {
                g_trace = (g.tick == traceTick);
                seed.beforeTick(g);
                stepTick(g, thenBtn != 0);
                g_trace = false;
                show(g.tick - 1, thenBtn != 0);
            }
            std::printf("after : tick %d dead=%d (uid %d) complete=%d x=%.2f y=%.2f\n", g.tick, g.died, g.killerUid, g.completed, g.p1.x, g.p1.y);
        }
        if (!renderOpt.imagePath.empty()) ap::render::renderImage(renderStart, plan, renderOpt);
        if (!renderOpt.videoPath.empty()) ap::render::renderVideo(renderStart, plan, renderOpt);
        return 0;
    }

    // "apsim render": renders exact hitboxes as a panoramic whole-level PNG image and/or a side-scrolling video
    int cmdRender(int argc, char** argv) {
        if (argc < 3) {
            std::fprintf(stderr,
                         "usage: apsim render <level.objects.jsonl> [--route macro.txt|macro.gdr.json] [--tps N] "
                         "[--image out.png] [--video out.mp4] [--from pct%%|tick] [--to pct%%|tick] "
                         "[--ppb N | --ppc N] [--split] [--ghost-freq N] [--res 720|1080|1440|2160|4320] "
                         "[--hitbox-trail [N] | --hitbox-trail-freq N] [--player-thickness N] [--width W] [--height H] [--fps F] [--speed S] [--zoom Z] "
                         "[--hitboxes|--no-hitboxes] [--objects|--no-objects] [--trail|--no-trail] [--inputs|--no-inputs] [--hud|--no-hud] "
                         "[--no-ghosts] [--noclip] [--seed N [--seed-mode tick|reset]] [--rec recording.jsonl]\n");
            return 2;
        }
        ap::render::MacroSeed seed;
        if (!parseMacroSeed(argc, argv, seed)) return 2;
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        std::string routePath;
        double tpsArg = -1.0;
        int legacyCadence = 0;
        Recording rec;
        Timeline tl;
        ap::render::RenderOptions opt;
        for (int i = 3; i < argc; ++i) {
            char const* a = argv[i];
            if ((!std::strcmp(a, "--route") || !std::strcmp(a, "--macro")) && i + 1 < argc)
                routePath = argv[++i];
            else if ((!std::strcmp(a, "--image") || !std::strcmp(a, "--render-image")) && i + 1 < argc)
                opt.imagePath = argv[++i];
            else if ((!std::strcmp(a, "--video") || !std::strcmp(a, "--render-video")) && i + 1 < argc)
                opt.videoPath = argv[++i];
            else if (!std::strcmp(a, "--tps") && i + 1 < argc)
                tpsArg = std::atof(argv[++i]);
            else if (!std::strcmp(a, "--cadence") && i + 1 < argc)
                legacyCadence = std::max(1, std::atoi(argv[++i]));
            else if (!std::strcmp(a, "--rec") && i + 1 < argc) {
                if (!loadRecording(argv[++i], rec, &err)) {
                    std::fprintf(stderr, "recording : %s\n", err.c_str());
                    return 1;
                }
                timelineFromRecording(rec, w, tl, 1);
            } else if ((!std::strcmp(a, "--from") || !std::strcmp(a, "--render-from")) && i + 1 < argc)
                ap::render::parseBound(argv[++i], opt.fromPct, opt.fromTick);
            else if ((!std::strcmp(a, "--to") || !std::strcmp(a, "--render-to")) && i + 1 < argc)
                ap::render::parseBound(argv[++i], opt.toPct, opt.toTick);
            else if ((!std::strcmp(a, "--width") || !std::strcmp(a, "--render-width")) && i + 1 < argc)
                opt.width = std::atoi(argv[++i]);
            else if ((!std::strcmp(a, "--height") || !std::strcmp(a, "--render-height")) && i + 1 < argc)
                opt.height = std::atoi(argv[++i]);
            else if ((!std::strcmp(a, "--res") || !std::strcmp(a, "--resolution") || !std::strcmp(a, "--render-res") || !std::strcmp(a, "--render-resolution")) && i + 1 < argc)
                ap::render::parseResolution(argv[++i], opt);
            else if ((!std::strcmp(a, "--ppb") || !std::strcmp(a, "--px-per-block") || !std::strcmp(a, "--render-ppb")) && i + 1 < argc)
                opt.pxPerBlock = std::atof(argv[++i]);
            else if ((!std::strcmp(a, "--ppc") || !std::strcmp(a, "--px-per-coord") || !std::strcmp(a, "--px-per-unit") || !std::strcmp(a, "--render-ppc")) && i + 1 < argc)
                opt.pxPerCoord = std::atof(argv[++i]);
            else if (!std::strcmp(a, "--split") || !std::strcmp(a, "--image-split") || !std::strcmp(a, "--render-split"))
                opt.splitImage = true;
            else if (!std::strcmp(a, "--no-split") || !std::strcmp(a, "--render-no-split"))
                opt.splitImage = false;
            else if ((!std::strcmp(a, "--ghost-freq") || !std::strcmp(a, "--ghost-every") || !std::strcmp(a, "--render-ghost-freq")) && i + 1 < argc)
                opt.ghostFreq = std::max(1, std::atoi(argv[++i]));
            else if (!std::strcmp(a, "--hitbox-trail") || !std::strcmp(a, "--render-hitbox-trail")) {
                opt.hitboxTrail = true;
                if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
                    opt.hitboxTrailFreq = std::max(1, std::atoi(argv[++i]));
            } else if (!std::strcmp(a, "--no-hitbox-trail") || !std::strcmp(a, "--render-no-hitbox-trail"))
                opt.hitboxTrail = false;
            else if ((!std::strcmp(a, "--hitbox-trail-freq") || !std::strcmp(a, "--trail-freq") || !std::strcmp(a, "--render-hitbox-trail-freq") || !std::strcmp(a, "--render-trail-freq")) && i + 1 < argc) {
                opt.hitboxTrail = true;
                opt.hitboxTrailFreq = std::max(1, std::atoi(argv[++i]));
            } else if ((!std::strcmp(a, "--hitbox-trail-interval") || !std::strcmp(a, "--trail-interval") || !std::strcmp(a, "--render-hitbox-trail-interval")) && i + 1 < argc) {
                opt.hitboxTrail = true;
                opt.hitboxTrailInterval = std::max(0.001, std::atof(argv[++i]));
            } else if ((!std::strcmp(a, "--player-thickness") || !std::strcmp(a, "--hitbox-thickness") || !std::strcmp(a, "--player-hitbox-thickness") ||
                        !std::strcmp(a, "--render-player-thickness") || !std::strcmp(a, "--render-hitbox-thickness") || !std::strcmp(a, "--render-player-hitbox-thickness")) && i + 1 < argc)
                opt.playerHitboxThickness = std::max(0.5, std::atof(argv[++i]));
            else if ((!std::strcmp(a, "--fps") || !std::strcmp(a, "--render-fps")) && i + 1 < argc)
                opt.fps = std::atoi(argv[++i]);
            else if ((!std::strcmp(a, "--speed") || !std::strcmp(a, "--render-speed")) && i + 1 < argc)
                opt.speed = std::atof(argv[++i]);
            else if ((!std::strcmp(a, "--zoom") || !std::strcmp(a, "--render-zoom")) && i + 1 < argc)
                opt.zoom = std::atof(argv[++i]);
            else if (!std::strcmp(a, "--hitboxes") || !std::strcmp(a, "--render-hitboxes"))
                opt.showHitboxes = true;
            else if (!std::strcmp(a, "--no-hitboxes") || !std::strcmp(a, "--render-no-hitboxes"))
                opt.showHitboxes = false;
            else if (!std::strcmp(a, "--objects") || !std::strcmp(a, "--render-objects"))
                opt.showObjects = true;
            else if (!std::strcmp(a, "--no-objects") || !std::strcmp(a, "--render-no-objects"))
                opt.showObjects = false;
            else if (!std::strcmp(a, "--trail") || !std::strcmp(a, "--render-trail"))
                opt.showTrail = true;
            else if (!std::strcmp(a, "--no-trail") || !std::strcmp(a, "--render-no-trail"))
                opt.showTrail = false;
            else if (!std::strcmp(a, "--inputs") || !std::strcmp(a, "--render-inputs"))
                opt.showInputs = true;
            else if (!std::strcmp(a, "--no-inputs") || !std::strcmp(a, "--render-no-inputs"))
                opt.showInputs = false;
            else if (!std::strcmp(a, "--hud") || !std::strcmp(a, "--render-hud"))
                opt.showHud = true;
            else if (!std::strcmp(a, "--no-hud") || !std::strcmp(a, "--render-no-hud"))
                opt.showHud = false;
            else if (!std::strcmp(a, "--no-ghosts") || !std::strcmp(a, "--render-no-ghosts"))
                opt.showMovingGhosts = false;
            else if (!std::strcmp(a, "--no-bounds"))
                opt.showModeBounds = false;
        }
        if (opt.imagePath.empty() && opt.videoPath.empty()) {
            std::fprintf(stderr, "render : specify --image <out.png> and/or --video <out.mp4>\n");
            return 2;
        }
        applyModFrames(w, legacyCadence);
        if (tpsArg > 0.0) w.setTps(tpsArg);
        Game g;
        setupGame(g, w);
        seed.afterReset(g);
        opt.seed = seed;
        if (hasFlag(argc, argv, "--noclip")) g.noclip = true;

        std::vector<uint8_t> plan;
        if (!routePath.empty()) {
            if (routePath.size() >= 5 && routePath.compare(routePath.size() - 5, 5, ".json") == 0) {
                std::ifstream mf(routePath);
                std::string jsonText((std::istreambuf_iterator<char>(mf)), std::istreambuf_iterator<char>());
                ap::jsonl::Value root;
                if (!ap::jsonl::Parser(jsonText).parse(root) || root.kind != ap::jsonl::Value::Object) {
                    std::fprintf(stderr, "macro : invalid JSON\n");
                    return 1;
                }
                if (auto const* setup = root.get("setup"); setup && setup->kind == ap::jsonl::Value::Object) {
                    std::vector<uint8_t> const setupPlan = routeOfGdr(setup->get("inputs"), setup->intOr("ticks", 0));
                    Game gSetup = g;
                    for (size_t si = 0; si < setupPlan.size() && !gSetup.died && !gSetup.completed; ++si) {
                        seed.beforeTick(gSetup);
                        stepTick(gSetup, setupPlan[si]);
                    }
                    resetGameWithCarryOver(g, captureCarryOver(gSetup, true));
                    seed.afterReset(g);
                }
                plan = routeOfGdr(root.get("inputs"), root.intOr("ticks", 0));
            } else {
                plan = readRoute(routePath, true);
                if (std::ifstream(routePath + ".setup").good()) {
                    std::vector<uint8_t> const setupPlan = readRoute(routePath + ".setup");
                    Game gSetup = g;
                    for (size_t si = 0; si < setupPlan.size() && !gSetup.died && !gSetup.completed; ++si) {
                        seed.beforeTick(gSetup);
                        stepTick(gSetup, setupPlan[si]);
                    }
                    resetGameWithCarryOver(g, captureCarryOver(gSetup, true));
                    seed.afterReset(g);
                }
            }
        }
        bool ok = true;
        if (!opt.imagePath.empty()) ok = ap::render::renderImage(g, plan, opt) && ok;
        if (!opt.videoPath.empty()) ok = ap::render::renderVideo(g, plan, opt) && ok;
        return ok ? 0 : 1;
    }

    // "apsim synthsearch [seed] [threads] [qy] [qv]": random level of spikes and blocks, tests the search on it
    int cmdSynthSearch(int argc, char** argv) {
        std::vector<char const*> pos;
        bool humanFlag = false;
        bool antiSecretFlag = true;
        for (int i = 2; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--human"))
                humanFlag = true;
            else if (!std::strcmp(argv[i], "--anti-secret-way"))
                antiSecretFlag = true;
            else if (!std::strcmp(argv[i], "--no-anti-secret-way"))
                antiSecretFlag = false;
            else
                pos.push_back(argv[i]);
        }
        unsigned seed = !pos.empty() ? static_cast<unsigned>(std::atoi(pos[0])) : 7u;
        std::mt19937 rng(seed);
        World w;
        w.levelName = "synthsearch";
        w.maxGameplayY = 2400;
        w.startX = 0;
        w.startY = 105;
        int uid = 1;
        float x = 500;
        while (x < 12000) {
            int kind = static_cast<int>(rng() % 4);
            if (kind == 0) {
                int n = 1 + static_cast<int>(rng() % 3);
                for (int i = 0; i < n; ++i) {
                    Obj spike = makeBlock(uid++, x + 30.f * i, 105, Hazard, 6, 12);
                    spike.id = 8;
                    w.objs.push_back(spike);
                }
                x += 30.f * n;
            } else if (kind == 1) {
                int h = 1 + static_cast<int>(rng() % 2);
                int len = 2 + static_cast<int>(rng() % 4);
                for (int i = 0; i < len; ++i)
                    for (int j = 0; j < h; ++j) w.objs.push_back(makeBlock(uid++, x + 30.f * i, 105 + 30.f * j));
                if (rng() % 2) {
                    Obj spike = makeBlock(uid++, x + 30.f * (len - 1), 105 + 30.f * h, Hazard, 6, 12);
                    spike.id = 8;
                    w.objs.push_back(spike);
                }
                x += 30.f * len;
            } else if (kind == 2) {
                int len = 2 + static_cast<int>(rng() % 3);
                for (int i = 0; i < len; ++i) w.objs.push_back(makeBlock(uid++, x + 30.f * i, 165));
                x += 30.f * len;
            }
            x += 90.f + 30.f * static_cast<float>(rng() % 6);
        }
        w.length = x + 300;
        w.build();
        Game g;
        setupGame(g, w);
        SearchOptions opt;
        opt.beamWidth = 500;
        opt.humanClicks = humanFlag;
        opt.antiSecretWay = antiSecretFlag;
        if (pos.size() > 1) opt.threads = std::atoi(pos[1]);
        if (pos.size() > 2) opt.quantY = static_cast<float>(std::atof(pos[2]));
        if (pos.size() > 3) opt.quantV = static_cast<float>(std::atof(pos[3]));
        std::printf("synthetic level : %zu objects, length %.0f (about %d ticks)\n", w.objs.size(), w.length,
                    static_cast<int>(w.length / 1.29825f));
        SearchResult r = searchPath(g, opt, nullptr, [](int t, int n) {
            if ((t % 2048) == 0) std::printf("  tick %d : %d states\n", t, n);
        });
        std::printf(
                "result : %s (%s) ; %zu ticks, %d presses, %ld ticks simulated, max layer %d, %d widenings, %d soft "
                "restarts, %d back-offs, %.3f s\n",
                r.success ? "OK" : "FAILED", r.why.c_str(), r.inputs.size(), r.presses, r.stats.ticksSimulated,
                r.stats.maxLayer, r.stats.widenings, r.stats.softRestarts, r.stats.hardPops, r.stats.seconds);
        Game replay;
        setupGame(replay, w);
        for (uint8_t b : r.inputs) {
            stepTick(replay, b);
            if (replay.died) break;
        }
        std::printf("replay : dead=%d complete=%d x=%.1f\n", replay.died, replay.completed, replay.p1.x);
        if (!r.success) {
            float const deadEndX = replay.p1.x;
            for (auto const& o : w.objs)
                if (o.x > deadEndX - 400 && o.x < deadEndX + 100)
                    std::printf("  obj uid %d type %d x=%.0f y=%.0f\n", o.uid, o.type, o.x, o.y);
        }
        return r.success ? 0 : 1;
    }

    // "apsim statediff": plays two macros up to a tick and prints how the two game states differ
    int cmdStateDiff(int argc, char** argv) {
        if (argc < 6) {
            std::fprintf(stderr, "usage: apsim statediff <level> <macroA> <macroB> <tick>\n");
            return 2;
        }
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        auto macroA = readRoute(argv[3]);
        auto macroB = readRoute(argv[4]);
        int const T = std::atoi(argv[5]);
        Game a;
        Game b;
        setupGame(a, w);
        setupGame(b, w);
        while (a.tick < T && !a.died && a.tick < static_cast<int>(macroA.size()))
            stepTick(a, macroA[static_cast<size_t>(a.tick)]);
        while (b.tick < T && !b.died && b.tick < static_cast<int>(macroB.size()))
            stepTick(b, macroB[static_cast<size_t>(b.tick)]);
        std::printf("A : tick %d x=%.4f y=%.4f yv=%.4f dead=%d ; B : tick %d x=%.4f y=%.4f yv=%.4f dead=%d\n", a.tick,
                    a.p1.x, a.p1.y, a.p1.yVelocity, a.died, b.tick, b.p1.x, b.p1.y, b.p1.yVelocity, b.died);
        std::printf("rng %u / %u ; objState %zu / %zu ; triggeredIDs %zu / %zu ; activatedObjectIDs %zu / %zu\n", a.rng,
                    b.rng, a.objState.size(), b.objState.size(), a.triggeredIDs.size(), b.triggeredIDs.size(),
                    a.activatedObjectIDs.size(), b.activatedObjectIDs.size());
        if (a.trig.on && b.trig.on)
            std::printf("triggers : fingerprint %08x / %08x ; heavy %016llx / %016llx ; dyn %s ; player part %s\n",
                        trigHashMain(a), trigHashMain(b), static_cast<unsigned long long>(trigHeavyHash(a.trig.r())),
                        static_cast<unsigned long long>(trigHeavyHash(b.trig.r())),
                        (a.trig.d && b.trig.d) ? (trigDynEqual(*a.trig.d, *b.trig.d) ? "equal" : "different") : "?",
                        trigPvEqual(a.trig, b.trig) ? "equal" : "different");
        auto dumpObj = [&](char const* tag, Game const& game, Game const& other) {
            for (auto const& e : game.objState.items) {
                auto const* otherState = other.objState.find(e.first);
                ObjState const& s = e.second;
                if (otherState && otherState->activated == s.activated &&
                    otherState->activatedByPlayer1 == s.activatedByPlayer1 &&
                    otherState->activatedByPlayer2 == s.activatedByPlayer2 && otherState->destroyed == s.destroyed)
                    continue;
                Obj const& obj = w.objs[static_cast<size_t>(e.first)];
                std::printf(
                        "  object only/different in %s : uid %d id %d x %.0f y %.0f (act %d p1 %d p2 %d destroyed "
                        "%d)\n",
                        tag, obj.uid, obj.id, obj.x, obj.y, s.activated, s.activatedByPlayer1, s.activatedByPlayer2,
                        s.destroyed);
            }
        };
        dumpObj("A", a, b);
        dumpObj("B", b, a);
        for (auto const& k : a.triggeredIDs.items)
            if (!b.triggeredIDs.count(k)) std::printf("  trigger touched only in A : uid %d\n", k.first);
        for (auto const& k : b.triggeredIDs.items)
            if (!a.triggeredIDs.count(k)) std::printf("  trigger touched only in B : uid %d\n", k.first);
        return 0;
    }

    // "apsim pathmap": plays a macro and writes the player path and nearby objects as jsonl (for tools/pathmap.py)
    int cmdPathMap(int argc, char** argv) {
        if (argc < 5) {
            std::fprintf(stderr, "usage: apsim pathmap <level> <macro.txt> <out.jsonl> [--every N] [--noclip] [--seed N [--seed-mode tick|reset]]\n");
            return 2;
        }
        ap::render::MacroSeed seed;
        if (!parseMacroSeed(argc, argv, seed)) return 2;
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        applyModFrames(w, 0);
        std::vector<uint8_t> const plan = readRoute(argv[3]);
        int every = 30;
        for (int i = 5; i < argc; ++i)
            if (!std::strcmp(argv[i], "--every") && i + 1 < argc) every = std::max(1, std::atoi(argv[++i]));
        Game g;
        setupGame(g, w);
        seed.afterReset(g);
        if (hasFlag(argc, argv, "--noclip")) g.noclip = true;
        std::FILE* f = std::fopen(argv[4], "w");
        if (!f) return 1;
        std::vector<char> seen(w.objs.size(), 0);
        std::vector<int> byX;
        std::vector<int> mobile;
        for (size_t i = 0; i < w.objs.size(); ++i) {
            Obj const& o = w.objs[i];
            if (o.type == Decoration && o.cls != 1) continue;
            if (o.cls == 1 && o.type == Modifier) continue;
            if (o.movable || w.mayHaveDyn[i] || (w.areaTarget.size() > i && w.areaTarget[i]))
                mobile.push_back(static_cast<int>(i));
            else
                byX.push_back(static_cast<int>(i));
        }
        std::sort(byX.begin(), byX.end(), [&](int a, int b) {
            return w.objs[static_cast<size_t>(a)].rect.x < w.objs[static_cast<size_t>(b)].rect.x;
        });
        auto dump = [&](int i) {
            Obj const& o = w.objs[static_cast<size_t>(i)];
            GObj obj = g.obj(i);
            Rect const r = obj.getObjectRect();
            std::fprintf(f, "{\"o\":[%d,%d,%d,%d,%.1f,%.1f,%.1f,%.1f,%d,%d]}\n", o.uid, o.id, o.type, o.cls, r.x, r.y,
                         r.w, r.h, obj.disabled() ? 1 : 0, g.tick);
        };
        auto sample = [&]() {
            float const x0 = g.p1.x - 900.f;
            float const x1 = g.p1.x + 1500.f;
            auto it = std::lower_bound(byX.begin(), byX.end(), x0 - 3000.f,
                                       [&](int a, float v) { return w.objs[static_cast<size_t>(a)].rect.x < v; });
            for (; it != byX.end() && w.objs[static_cast<size_t>(*it)].rect.x <= x1; ++it) {
                Obj const& o = w.objs[static_cast<size_t>(*it)];
                if (seen[static_cast<size_t>(*it)] || o.rect.x + o.rect.w < x0) continue;
                seen[static_cast<size_t>(*it)] = 1;
                dump(*it);
            }
            for (int i : mobile) {
                if (seen[static_cast<size_t>(i)]) continue;
                Rect const r = g.obj(i).getObjectRect();
                if (r.x + r.w < x0 || r.x > x1) continue;
                seen[static_cast<size_t>(i)] = 1;
                dump(i);
            }
        };
        sample();
        for (size_t i = 0; i < plan.size() && !g.died && !g.completed; ++i) {
            uint8_t const b = plan[i];
            seed.beforeTick(g);
            stepTick(g, b);
            std::fprintf(f, "{\"p\":[%d,%.2f,%.2f,%d,%d,\"%c\",%.2f,%d]}\n", g.tick - 1, g.p1.x, g.p1.y, b & 1,
                         g.p1.isUpsideDown ? 1 : 0, modeChar(g.p1), g.p1.vehicleSize, g.isDualMode ? 1 : 0);
            if (g.isDualMode) std::fprintf(f, "{\"p2\":[%d,%.2f,%.2f]}\n", g.tick - 1, g.p2.x, g.p2.y);
            if ((g.tick % every) == 0) sample();
        }
        std::fprintf(f, "{\"end\":[%d,%d,%d,%.2f,%.2f,%d]}\n", g.tick, g.died ? 1 : 0, g.killerUid, g.p1.x, g.p1.y,
                     g.completed ? 1 : 0);
        std::fclose(f);
        std::printf("map : tick %d dead=%d (killer %d) complete=%d x=%.1f y=%.1f -> %s\n", g.tick, g.died ? 1 : 0,
                    g.killerUid, g.completed ? 1 : 0, g.p1.x, g.p1.y, argv[4]);
        return 0;
    }

    // "apsim snap": plays a macro up to a tick and writes the objects around the player as jsonl (for tools/snap.py)
    int cmdSnap(int argc, char** argv) {
        if (argc < 6) {
            std::fprintf(stderr,
                         "usage: apsim snap <level> <macro.txt> <tick|-1> <out.jsonl> [--win W] [--then 0|1 N] "
                         "[--noclip] [--seed N [--seed-mode tick|reset]]\n");
            return 2;
        }
        ap::render::MacroSeed seed;
        if (!parseMacroSeed(argc, argv, seed)) return 2;
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        applyModFrames(w, 0);
        std::vector<uint8_t> const plan = readRoute(argv[3]);
        int const T = std::atoi(argv[4]);
        float win = 600.f;
        int thenBtn = -1;
        int thenN = 0;
        float atX = 0;
        float atY = 0;
        bool haveAt = false;
        for (int i = 6; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--win") && i + 1 < argc)
                win = static_cast<float>(std::atof(argv[++i]));
            else if (!std::strcmp(argv[i], "--then") && i + 2 < argc) {
                thenBtn = std::atoi(argv[++i]);
                thenN = std::atoi(argv[++i]);
            } else if (!std::strcmp(argv[i], "--at") && i + 2 < argc) {
                atX = static_cast<float>(std::atof(argv[++i]));
                atY = static_cast<float>(std::atof(argv[++i]));
                haveAt = true;
            }
        }
        Game g;
        setupGame(g, w);
        seed.afterReset(g);
        if (hasFlag(argc, argv, "--noclip")) g.noclip = true;
        std::FILE* f = std::fopen(argv[5], "w");
        auto step = [&](uint8_t b) {
            seed.beforeTick(g);
            stepTick(g, b);
            std::fprintf(f, "{\"p\":[%d,%.2f,%.2f,%d,%d,\"%c\",%.2f]}\n", g.tick - 1, g.p1.x, g.p1.y, b ? 1 : 0,
                         g.p1.isUpsideDown ? 1 : 0, modeChar(g.p1), g.p1.vehicleSize);
            if (g.isDualMode) std::fprintf(f, "{\"p2\":[%d,%.2f,%.2f]}\n", g.tick - 1, g.p2.x, g.p2.y);
        };
        for (size_t i = 0; i < plan.size() && !g.died && !g.completed && (T < 0 || static_cast<int>(i) < T); ++i)
            step(plan[i]);
        for (int k = 0; k < thenN && !g.died && !g.completed; ++k) step(thenBtn != 0);
        float const cx = haveAt ? atX : g.p1.x;
        float const cy = haveAt ? atY : g.p1.y;
        for (size_t i = 0; i < w.objs.size(); ++i) {
            Obj const& o = w.objs[i];
            if (o.type == Decoration && o.cls != 1) continue;
            GObj obj = g.obj(static_cast<int>(i));
            Rect r = obj.getObjectRect();
            if (std::fabs(r.x + r.w * 0.5f - cx) > win || std::fabs(r.y + r.h * 0.5f - cy) > win) continue;
            {
                float scaleX = o.scaleX;
                float scaleY = o.scaleY;
                if (g.trig.on) trigScaleAbs(g, static_cast<int>(i), scaleX, scaleY);
                std::fprintf(f, "{\"o\":[%d,%d,%d,%d,%.2f,%.2f,%.2f,%.2f,%d],\"rot\":%.2f,\"scl\":[%.4f,%.4f]}\n",
                             o.uid, o.id, o.type, o.cls, r.x, r.y, r.w, r.h, obj.disabled() ? 1 : 0, obj.rotation(),
                             scaleX, scaleY);
            }
        }
        std::fprintf(f, "{\"end\":[%d,%d,%d,%.2f,%.2f]}\n", g.tick, g.died ? 1 : 0, g.killerUid, cx, cy);
        std::fclose(f);
        std::printf("snapshot at tick %d (dead=%d killer %d) x=%.1f y=%.1f -> %s\n", g.tick, g.died, g.killerUid, cx,
                    cy, argv[5]);
        return 0;
    }

    // "apsim robust": measures the timing window of each press of a macro, --apply centers them
    int cmdRobust(int argc, char** argv) {
        if (argc < 4) {
            std::fprintf(stderr, "usage: apsim robust <level> <macro.txt> [--apply] [--out f] [--shift W] [--threads N]\n");
            return 2;
        }
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        std::vector<uint8_t> const inputs = readRoute(argv[3]);
        RobustOptions robustOpt;
        robustOpt.apply = false;
        std::string out;
        double tpsArg = -1.0;
        for (int i = 4; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--apply"))
                robustOpt.apply = true;
            else if (!std::strcmp(argv[i], "--out") && i + 1 < argc)
                out = argv[++i];
            else if (!std::strcmp(argv[i], "--shift") && i + 1 < argc)
                robustOpt.maxShift = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--tps") && i + 1 < argc)
                tpsArg = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--recovery"))
                robustOpt.recoverySafe = true;
            else if (!std::strcmp(argv[i], "--recovery-horizon") && i + 1 < argc)
                robustOpt.recoveryHorizon = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--recovery-beam") && i + 1 < argc)
                robustOpt.recoveryBeam = std::atoi(argv[++i]);
            else if (!std::strcmp(argv[i], "--threads") && i + 1 < argc)
                robustOpt.threads = std::atoi(argv[++i]);
        }
        if (tpsArg > 0.0) w.setTps(tpsArg);
        robustOpt.tps = w.tps;
        Game g;
        setupGame(g, w);
        auto t0 = std::chrono::steady_clock::now();
        RobustReport rep;
        std::vector<uint8_t> result = robustifyPlan(g, inputs, robustOpt, &rep);
        double const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf(
                "presses : %d ; measured windows : mean %.2f ticks, minimum %d ; 1 tick : %d (releases : %d) ; unknown "
                ": %d ; edges centered : %d ; recovery used %d centered %d ; validated %d (%.2f s)\n",
                rep.segments, rep.avgWindow, rep.minWindow, rep.narrow, rep.narrowRelease, rep.noConverge, rep.moved,
                rep.recoveryUsed, rep.recoveryCentered, rep.validated ? 1 : 0, seconds);
        std::map<int, int> hist;
        for (int v : rep.windows) ++hist[v];
        std::printf("histogram :");
        for (auto const& [k, n] : hist) std::printf(" %d:%d", k, n);
        std::printf("\n");
        if (!out.empty()) {
            std::ofstream outFile(out);
            outFile << routeText(result);
            outFile << "\n";
        }
        return 0;
    }

    // "apsim bench <level> [ticks] [macro] [recording]": ticks per second, random inputs or along a macro
    int cmdBench(int argc, char** argv) {
        if (argc < 3) {
            std::fprintf(stderr, "usage: apsim bench <level.objects.jsonl> [ticks] [--noclip]\n");
            return 2;
        }
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyEnvContext(w);
        double tpsArg = -1.0;
        std::vector<char const*> posArgs;
        for (int i = 3; i < argc; ++i) {
            if (!std::strcmp(argv[i], "--tps") && i + 1 < argc)
                tpsArg = std::atof(argv[++i]);
            else if (!std::strcmp(argv[i], "--noclip"))
                continue;
            else
                posArgs.push_back(argv[i]);
        }
        if (tpsArg > 0.0) w.setTps(tpsArg);
        long total = !posArgs.empty() ? std::atol(posArgs[0]) : 2000000;
        Game g;
        setupGame(g, w);
        if (posArgs.size() > 2) {
            Recording ctxRecording;
            if (loadRecording(posArgs[2], ctxRecording, &err)) {
                applyAttemptContext(ctxRecording, w);
                if (tpsArg > 0.0) w.setTps(tpsArg);
                setupGame(g, w);
            }
        }
        if (hasFlag(argc, argv, "--noclip")) g.noclip = true;

        if (posArgs.size() > 1) {
            std::vector<uint8_t> const mac = readRoute(posArgs[1], true);
            if (g.trig.on && g.trig.h) {
                TrigMotion const& motion0 = g.trig.r().M();
                if (motion0.pset)
                    std::printf("player part : %zu groups, %zu objects (%zu with collision), player triggers %s\n",
                                motion0.pset->groups.size(), motion0.pset->objs.size(), motion0.pset->collObjs.size(),
                                motion0.pset->trigObjs ? "yes" : "no");
                else
                    std::printf("player part : none\n");
            }
            auto t0 = std::chrono::steady_clock::now();
            long done = 0;
            Game h;
            constexpr int every = 2048;
            double tPrev = 0;
            double copySec = 0;
            double copySecPrev = 0;
            float xPrev = g.p1.x;
            for (int t = 0; t < static_cast<int>(mac.size()) && done < total && !g.died && !g.completed; ++t, ++done) {
                auto const c0 = std::chrono::steady_clock::now();
                h = g;
                copySec += std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count();
                stepTick(h, mac[static_cast<size_t>(t)]);
                g = std::move(h);
                if (((t + 1) % every) == 0) {
                    double const tNow = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                    std::printf(
                            "  tick %d : %.3f s (%.1f us/tick, copy %.1f) x %.0f..%.0f mode %c%s dyn %zu cmds %zu os "
                            "%zu trig %zu\n",
                            t + 1, tNow, (tNow - tPrev) * 1e6 / every, (copySec - copySecPrev) * 1e6 / every, xPrev,
                            g.p1.x, modeChar(g.p1), g.isDualMode ? " dual" : "",
                            g.trig.on ? g.trig.rd().objDyn.size() : size_t{0},
                            g.trig.on ? g.trig.r().M().cmds.size() : size_t{0}, static_cast<size_t>(g.osSize()),
                            static_cast<size_t>(g.triggeredIDs.size()));
                    if (g.trig.on && g.trig.h) {
                        World const& W = *g.world;
                        size_t decoOnly = 0;
                        size_t decoCenter = 0;
                        size_t gameplay = 0;
                        size_t groupsRelevant = 0;
                        size_t groupsDeco = 0;
                        for (auto const& kv : g.trig.rd().objDyn) {
                            Obj const& o = W.objs[static_cast<size_t>(kv.first)];
                            if (o.type == Decoration) {
                                if (W.centerLike[static_cast<size_t>(kv.first)])
                                    ++decoCenter;
                                else
                                    ++decoOnly;
                            } else {
                                ++gameplay;
                            }
                        }
                        for (auto const& kv : g.trig.r().M().groupOff) {
                            if (W.relevantGroup(kv.first))
                                ++groupsRelevant;
                            else
                                ++groupsDeco;
                        }
                        std::printf(
                                "      own entries : %zu gameplay, %zu decoration center, %zu decoration only ; offset "
                                "groups : %zu observable, %zu decoration only\n",
                                gameplay, decoCenter, decoOnly, groupsRelevant, groupsDeco);
                    }
                    if (g.trig.on && g.trig.h && g.trig.r().M().pset) {
                        auto const& P = *g.trig.r().M().pset;
                        World const& W = *g.world;
                        size_t nDeco = 0;
                        size_t nInert = 0;
                        size_t nTrig = 0;
                        size_t nCen = 0;
                        for (int i : P.objs) {
                            Obj const& o = W.objs[static_cast<size_t>(i)];
                            if (o.type == Decoration)
                                ++nDeco;
                            else if (W.decoLikeAt(i))
                                ++nInert;
                            else if (o.cls == 1)
                                ++nTrig;
                            if (W.centerLike[static_cast<size_t>(i)]) ++nCen;
                        }
                        std::printf(
                                "      player part : %zu groups, %zu objects (%zu with collision ; %zu decorations, "
                                "%zu triggers without effect, %zu other cls 1, %zu centers), player triggers %s\n",
                                P.groups.size(), P.objs.size(), P.collObjs.size(), nDeco, nInert, nTrig, nCen,
                                P.trigObjs ? "yes" : "no");
                    }
                    tPrev = tNow;
                    xPrev = g.p1.x;
                    copySecPrev = copySec;
                }
            }
            double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::printf("%ld ticks in %.3f s : %.0f ticks/s (dead %d complete %d x %.1f)\n", done, seconds,
                        done / seconds, g.died ? 1 : 0, g.completed ? 1 : 0, g.p1.x);
            return 0;
        }

        std::mt19937 rng(1);
        auto t0 = std::chrono::steady_clock::now();
        long done = 0;
        bool btn = false;
        while (done < total) {
            if ((rng() & 15) == 0) btn = !btn;
            stepTick(g, btn);
            ++done;
            if (g.died || g.completed) g.reset();
        }
        double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("%ld ticks en %.3f s : %.0f ticks/s\n", done, seconds, done / seconds);
        return 0;
    }

}

namespace {
    // "apsim xworld": checks that no state leaks from one level to another
    int cmdXWorld(int argc, char** argv) {
        if (argc < 4) {
            std::fprintf(stderr, "usage: apsim xworld <level1[:macro]> <level2[:macro]> [...]\n");
            return 2;
        }
        std::vector<std::pair<std::string, std::string>> files;
        for (int i = 2; i < argc; ++i) {
            std::string arg = argv[i];
            auto const colon = arg.find(':');
            if (colon == std::string::npos)
                files.emplace_back(arg, std::string());
            else
                files.emplace_back(arg.substr(0, colon), arg.substr(colon + 1));
        }
        constexpr int steps = 600;
        constexpr int rounds = 2;
        struct Row {
            uint32_t h;
            float x;
            float y;
        };
        int bad = 0;
        for (int round = 0; round < rounds; ++round)
            for (auto const& [file, mac] : files) {
                auto w = std::make_shared<World>();
                std::string err;
                if (!loadLevel(file, *w, &err)) {
                    std::fprintf(stderr, "%s : %s\n", file.c_str(), err.c_str());
                    return 1;
                }
                applyModFrames(*w, 0);
                std::vector<uint8_t> inputs;
                if (!mac.empty()) {
                    inputs = readRoute(mac, true);
                    if (inputs.empty()) {
                        std::fprintf(stderr, "%s : empty macro\n", mac.c_str());
                        return 1;
                    }
                } else {
                    inputs.assign(static_cast<size_t>(steps), 0);
                }
                Game g;
                setupGame(g, *w);
                Game ref;
                std::vector<Row> refTrace;
                std::thread([&] {
                    setupGame(ref, *w);
                    Game r = ref;
                    for (size_t t = 0; t < inputs.size() && !r.died && !r.completed; ++t) {
                        stepTick(r, inputs[t]);
                        refTrace.push_back({trigHash(r), r.p1.x, r.p1.y});
                    }
                }).join();
                auto advOk = [&](Game const& x) {
                    if (!x.trig.on || !x.trig.h) return true;
                    for (auto const& adv : x.trig.r().M().advs)
                        if (adv.def < 0 || static_cast<size_t>(adv.def) >= w->advDefs.size()) return false;
                    return true;
                };
                int trigDiff = -1;
                auto replay = [&](Game x) {
                    for (size_t t = 0; t < refTrace.size(); ++t) {
                        stepTick(x, inputs[t]);
                        if (!advOk(x)) return -2 - x.tick;
                        if (x.p1.x != refTrace[t].x || x.p1.y != refTrace[t].y) return x.tick;
                        if (trigDiff < 0 && trigHash(x) != refTrace[t].h) trigDiff = x.tick;
                    }
                    return -1;
                };
                size_t const advCount = g.trig.on && g.trig.h ? g.trig.r().M().advs.size() : 0;
                size_t const refAdvCount = ref.trig.on && ref.trig.h ? ref.trig.r().M().advs.size() : 0;
                bool const okAdv = advOk(g);
                bool const same0 = trigHash(g) == trigHash(ref) && g.p1.x == ref.p1.x && g.p1.y == ref.p1.y;
                int divOther = -1;
                int divHere = -1;
                if (okAdv) {
                    std::thread([&] { divOther = replay(g); }).join();
                    divHere = replay(g);
                }
                bool const ok = okAdv && same0 && divOther == -1 && divHere == -1;
                std::string name = file;
                if (auto slash = name.find_last_of('/'); slash != std::string::npos) name = name.substr(slash + 1);
                auto divTxt = [](char const* where, int d) {
                    return d == -1   ? std::string()
                           : d <= -2 ? ", " + std::string(where) + " : foreign advanced follow at tick " +
                                               std::to_string(-2 - d)
                                     : ", " + std::string(where) + " : diverges at tick " + std::to_string(d);
                };
                std::printf("[%d] %-48s world %p : %zu ticks, advs %zu (ref %zu), %zu defs, start %s%s%s%s%s\n", round,
                            name.c_str(), static_cast<void*>(w.get()), refTrace.size(), advCount, refAdvCount,
                            w->advDefs.size(), same0 ? "same" : "DIFFERENT",
                            okAdv ? "" : ", ADVANCED FOLLOW OF ANOTHER LEVEL", divTxt("new thread", divOther).c_str(),
                            divTxt("this thread", divHere).c_str(),
                            trigDiff >= 0 ? (" (triggers : gap without effect on the player at tick " +
                                             std::to_string(trigDiff) + ")")
                                                    .c_str()
                                          : "");
                std::fflush(stdout);
                if (!ok) ++bad;
            }
        std::printf("%s\n", bad ? "xworld : CONTAMINATION from one level to another" : "xworld : OK");
        return bad ? 1 : 0;
    }
}

// reads the command and runs it
namespace {
    // "apsim synthw2": deterministic unit tests for TPS scaling, Wave 1 trigger fixes,
    // search key/class/diversity fixes, 2P independent cooldowns, gap=1 backoff, and robustifyPlan strict validation
    int cmdSynthW2() {
        Checks check;

        // 1. TPS parameterization (60, 120, 240, 480, 1000, 143.98)
        {
            double const rates[] = {60.0, 120.0, 240.0, 480.0, 1000.0, 143.98};
            auto runAirStep = [](double tps, int speedIdx, int nTicks, float& dx1, double& dyv1, double& levelTime) {
                World w;
                w.levelName = "tps_test";
                w.length = 5000.f;
                w.maxGameplayY = 2400.f;
                w.startX = 0.f;
                w.startY = 1285.f;
                w.startSpeed = speedIdx;
                w.setTps(tps);
                w.build();
                Game g;
                setupGame(g, w);
                float const x0 = g.p1.x;
                double const yv0 = g.p1.yVelocity;
                stepTick(g, 0);
                dx1 = g.p1.x - x0;
                dyv1 = g.p1.yVelocity - yv0;
                for (int i = 1; i < nTicks; ++i) stepTick(g, 0);
                levelTime = g.levelTime;
            };
            float dx240 = 0.f;
            double dyv240 = 0.0;
            double lt240 = 0.0;
            runAirStep(240.0, 1, 240, dx240, dyv240, lt240);
            World wDefault;
            World w240;
            w240.setTps(240.0);
            check(wDefault.stepScale() == 0.25 && w240.stepScale() == 0.25 &&
                  wDefault.stepSec() == (1.0 / 240.0) && w240.stepSec() == (1.0 / 240.0),
                  "tps : 240.0 is bit-exact with default World");
            bool allScaled = true;
            for (double tps : rates) {
                float dx1 = 0.f;
                double dyv1 = 0.0;
                double lt = 0.0;
                int const ticks = std::max(1, static_cast<int>(std::llround(tps)));
                runAirStep(tps, 1, ticks, dx1, dyv1, lt);
                double const ratio = 240.0 / tps;
                bool const okDx = std::fabs(dx1 - dx240 * ratio) < 1e-4;
                // GD rounds yVelocity to 0.001 via gdRound3 each step, so scaled diff can vary by <= 0.0005 * (1 + ratio)
                bool const okDv = std::fabs(dyv1 - dyv240 * ratio) <= 0.0005 * (1.0 + ratio) + 1e-6;
                bool const okLt = std::fabs(lt - static_cast<double>(ticks) / tps) < 1e-3;
                if (!okDx || !okDv || !okLt) {
                    std::printf("    tps %.2f mismatch: dx=%.5f(exp %.5f) dyv=%.5f(exp %.5f) lt=%.5f(exp %.5f)\n",
                                tps, dx1, dx240 * ratio, dyv1, dyv240 * ratio, lt, static_cast<double>(ticks) / tps);
                    allScaled = false;
                }
                if (tps == 480.0) {
                    std::printf("    tps 480 speed 0.7 tick-1: dx=%.5f dyv=%.5f\n", dx1, dyv1);
                    check(std::fabs(dx1 - 0.5233) < 0.002 && std::fabs(dyv1 - (-0.1060)) < 0.002,
                          "tps : 480 TPS matches real GD tick-1 (dx~0.5233, dyv~-0.1060)");
                }
            }
            check(allScaled, "tps : 60/120/240/480/1000/143.98 scale dx, dyv, and levelTime consistently");
        }

        // 2. EventTrigger 3604 single-player filter (key 525: 0=both, 1=P1, 2=P2 + wildcard fallback)
        {
            World w;
            w.levelName = "ev3604";
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.twoPlayer = true;
            w.enable22 = true;
            w.hasTriggerData = true;
            auto addEv = [&](int uid, int targetGroup, int playerFilter) {
                Obj o = makeEffect(uid, ObjId::EventTrigger, Modifier, 1.0f, 500.f, 30.f, 30.f);
                o.trigger = true;
                w.trigMut(o).targetGroup = targetGroup;
                ExtProps ex;
                ex.lists.push_back({430, {static_cast<double>(GameEvent::JumpPush)}});
                ex.kv.push_back({525, static_cast<double>(playerFilter)});
                o.ext = static_cast<int>(w.ext.size());
                w.ext.push_back(std::move(ex));
                w.objs.push_back(o);
            };
            auto addPickup = [&](int uid, short group, int itemId) {
                Obj o = makeEffect(uid, ObjId::PickupTrigger, Modifier, 1.0f, 600.f, 30.f, 30.f);
                o.trigger = true;
                o.spawnTriggered = true;
                w.trigMut(o).itemID = itemId;
                w.trigMut(o).count = 1;
                w.addGroup(o, group);
                w.objs.push_back(o);
            };
            addEv(1, 10, 0);
            addEv(2, 11, 1);
            addEv(3, 12, 2);
            addPickup(10, 10, 100);
            addPickup(11, 11, 101);
            addPickup(12, 12, 102);
            w.build();
            analyzeTriggers(w);
            w.build();

            Game g1;
            setupGame(g1, w);
            g1.isDualMode = true;
            g1.p2 = g1.p1;
            g1.p2.uniqueID = 2;
            g1.p1.uniqueID = 1;
            for (int i = 0; i < 3; ++i) stepTick(g1, 0);
            trigGameEvent(g1, GameEvent::JumpPush, 0, g1.p1.uniqueID);
            check(trigItemValue(g1, 100) == 1 && trigItemValue(g1, 101) == 1 && trigItemValue(g1, 102) == 0,
                  "event3604 : P1 fires filter 0 (both) and 1 (P1), not 2 (P2)");

            Game g2;
            setupGame(g2, w);
            g2.isDualMode = true;
            g2.p2 = g2.p1;
            g2.p2.uniqueID = 2;
            g2.p1.uniqueID = 1;
            for (int i = 0; i < 3; ++i) stepTick(g2, 0);
            trigGameEvent(g2, GameEvent::JumpPush, 0, g2.p2.uniqueID);
            check(trigItemValue(g2, 100) == 1 && trigItemValue(g2, 101) == 0 && trigItemValue(g2, 102) == 1,
                  "event3604 : P2 fires filter 0 (both) and 2 (P2), not 1 (P1)");

            // Wildcard fallback only (no filter 1/2 listeners)
            World wWild;
            wWild.levelName = "ev3604_wild";
            wWild.length = 3000.f;
            wWild.maxGameplayY = 2400.f;
            wWild.startX = 0.f;
            wWild.startY = 105.f;
            wWild.twoPlayer = true;
            wWild.enable22 = true;
            wWild.hasTriggerData = true;
            {
                Obj o = makeEffect(1, ObjId::EventTrigger, Modifier, 1.0f, 500.f, 30.f, 30.f);
                o.trigger = true;
                wWild.trigMut(o).targetGroup = 20;
                ExtProps ex;
                ex.lists.push_back({430, {static_cast<double>(GameEvent::JumpPush)}});
                ex.kv.push_back({525, 0.0});
                o.ext = static_cast<int>(wWild.ext.size());
                wWild.ext.push_back(std::move(ex));
                wWild.objs.push_back(o);
                Obj p = makeEffect(2, ObjId::PickupTrigger, Modifier, 1.0f, 600.f, 30.f, 30.f);
                p.trigger = true;
                p.spawnTriggered = true;
                wWild.trigMut(p).itemID = 200;
                wWild.trigMut(p).count = 1;
                wWild.addGroup(p, 20);
                wWild.objs.push_back(p);
            }
            wWild.build();
            analyzeTriggers(wWild);
            wWild.build();
            Game gw;
            setupGame(gw, wWild);
            gw.isDualMode = true;
            gw.p1.uniqueID = 1;
            gw.p2.uniqueID = 2;
            for (int i = 0; i < 3; ++i) stepTick(gw, 0);
            trigGameEvent(gw, GameEvent::JumpPush, 0, gw.p2.uniqueID);
            check(trigItemValue(gw, 200) == 1, "event3604 : wildcard (525=0) fallback fires on P2 event");
        }

        // 3. TeleportTrigger 3022 tpRedirectDash (vector rotation, dashAngle, sideways)
        {
            auto testRedirect = [](bool sideways) -> std::tuple<double, double, double> {
                World w;
                w.levelName = "tp_dash";
                w.length = 3000.f;
                w.maxGameplayY = 2400.f;
                w.startX = 0.f;
                w.startY = 200.f;
                w.hasTriggerData = true;
                Obj tp = makeEffect(1, ObjId::TeleportTrigger, Modifier, 50.f, 200.f, 30.f, 30.f);
                tp.trigger = true;
                tp.tpRedirectDash = true;
                w.trigMut(tp).targetGroup = 5;
                w.objs.push_back(tp);
                // Target portal id 2064 (base 180°), rot = 90° -> tpAngle = 180 - 90 = 90° (upward)
                Obj dest = makeEffect(2, 2064, TeleportPortal, 300.f, 300.f, 30.f, 30.f);
                dest.rot = 90.f;
                w.addGroup(dest, 5);
                w.objs.push_back(dest);
                w.build();
                analyzeTriggers(w);
                w.build();
                Game g;
                setupGame(g, w);
                g.p1.isDashing = true;
                g.p1.dashX = 1.0;
                g.p1.dashY = 0.0;
                g.p1.dashAngle = 0.0;
                g.p1.isSideways = sideways;
                triggerObject(g, 0, g.p1.uniqueID);
                return {g.p1.dashX, g.p1.dashY, g.p1.dashAngle};
            };
            auto [dxN, dyN, angN] = testRedirect(false);
            auto [dxS, dyS, angS] = testRedirect(true);
            check(std::fabs(dxN) < 0.05 && dyN > 0.95 && std::fabs(angN - (-270.0)) < 1.5,
                  "tp3022 : tpRedirectDash rotates dash vector and updates dashAngle (normal)");
            check(dxS > 0.95 && std::fabs(dyS) < 0.05 && std::fabs(angS - (-180.0)) < 1.5,
                  "tp3022 : tpRedirectDash swaps vector components and shifts dashAngle (sideways)");
        }

        // 4. RotateGameplay 2900 m_instantOffset (rgFlags & 16)
        {
            World w;
            w.levelName = "rg2900";
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.hasTriggerData = true;
            Obj tNo = makeEffect(1, ObjId::RotateGameplayTrigger, Modifier, 50.f, 200.f, 30.f, 30.f);
            tNo.trigger = true;
            w.trigMut(tNo).rgFlags = 64 | 8;
            Obj tYes = makeEffect(2, ObjId::RotateGameplayTrigger, Modifier, 100.f, 200.f, 30.f, 30.f);
            tYes.trigger = true;
            w.trigMut(tYes).rgFlags = 64 | 8 | 16;
            w.objs.push_back(tNo);
            w.objs.push_back(tYes);
            w.build();
            analyzeTriggers(w);
            w.build();
            Game g;
            setupGame(g, w);
            g.cam.u30[0] = 0.f;
            g.cam.u30[1] = 0.f;
            triggerObject(g, 0, 0);
            bool const unchangedWithoutBit = (g.cam.u30[0] == 0.f && g.cam.u30[1] == 0.f);
            triggerObject(g, 1, 0);
            bool const setWithBit = (g.cam.u30[0] == 1.f && g.cam.u30[1] == 1.f);
            check(unchangedWithoutBit && setWithBit, "rg2900 : rgFlags & 16 sets m_instantOffset (cam.u30 = 1)");
        }

        // 5. Reset 3618 resetting Checkpoint 2063
        {
            World w;
            w.levelName = "reset3618";
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.hasTriggerData = true;
            Obj cp = makeEffect(100, ObjId::Checkpoint, Modifier, 200.f, 105.f, 30.f, 30.f);
            w.addGroup(cp, 7);
            Obj rst = makeEffect(101, 3618, Modifier, 250.f, 105.f, 30.f, 30.f);
            rst.trigger = true;
            w.trigMut(rst).targetGroup = 7;
            w.objs.push_back(cp);
            w.objs.push_back(rst);
            w.build();
            analyzeTriggers(w);
            w.build();
            Game g;
            setupGame(g, w);
            g.triggeredIDs.insert(std::make_pair(100, g.p1.uniqueID));
            g.triggeredIDs.insert(std::make_pair(100, g.p2.uniqueID));
            g.osMut(0).activated = true;
            g.osMut(0).destroyed = true;
            triggerObject(g, 1, 0);
            bool const erasedP1 = !g.triggeredIDs.count(std::make_pair(100, g.p1.uniqueID));
            bool const erasedP2 = !g.triggeredIDs.count(std::make_pair(100, g.p2.uniqueID));
            bool const clearedSt = !g.osFind(0)->activated && !g.osFind(0)->destroyed;
            check(erasedP1 && erasedP2 && clearedSt, "reset3618 : clears Checkpoint 2063 triggeredIDs (P1/P2) and state");
        }

        // 6. FNode::key with target >= 1000 & center >= 1000 (no collision vs old target*1000+center)
        {
            World w;
            w.levelName = "fnode64";
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.hasTriggerData = true;
            // Old key formula: 1*1000 + 1000 == 2*1000 + 0 == 2000; also test target=1001,center=1000 vs target=1002,center=0
            Obj bT1 = makeBlock(1, 500.f, 300.f);
            w.addGroup(bT1, 1001);
            Obj bT2 = makeBlock(2, 500.f, 400.f);
            w.addGroup(bT2, 1002);
            Obj bC1 = makeBlock(3, 500.f, 500.f);
            w.addGroup(bC1, 1000);
            Obj bC2 = makeBlock(4, 500.f, 600.f);
            w.addGroup(bC2, 2000);
            Obj f1 = makeEffect(10, ObjId::FollowTrigger, Modifier, 10.f, 700.f, 30.f, 30.f);
            f1.trigger = true;
            w.trigMut(f1).targetGroup = 1001;
            w.trigMut(f1).centerGroup = 1000;
            w.trigMut(f1).duration = 2.0f;
            w.trigMut(f1).followXMod = 1.f;
            w.trigMut(f1).followYMod = 1.f;
            Obj f2 = makeEffect(11, ObjId::FollowTrigger, Modifier, 10.f, 750.f, 30.f, 30.f);
            f2.trigger = true;
            w.trigMut(f2).targetGroup = 1002;
            w.trigMut(f2).centerGroup = 2000;
            w.trigMut(f2).duration = 2.0f;
            w.trigMut(f2).followXMod = 1.f;
            w.trigMut(f2).followYMod = 1.f;
            Obj f3 = makeEffect(12, ObjId::FollowTrigger, Modifier, 10.f, 800.f, 30.f, 30.f);
            f3.trigger = true;
            w.trigMut(f3).targetGroup = 1003;
            w.trigMut(f3).centerGroup = 1000;
            w.trigMut(f3).duration = 2.0f;
            w.trigMut(f3).followXMod = 1.f;
            w.trigMut(f3).followYMod = 1.f;
            Obj bT3 = makeBlock(5, 500.f, 450.f);
            w.addGroup(bT3, 1003);
            Obj m1 = makeEffect(20, ObjId::MoveTrigger, Modifier, 15.f, 700.f, 30.f, 30.f);
            m1.trigger = true;
            w.trigMut(m1).targetGroup = 1000;
            w.trigMut(m1).mvX = 0.f;
            w.trigMut(m1).mvY = 50.f;
            w.trigMut(m1).duration = 0.0f;
            Obj m2 = makeEffect(21, ObjId::MoveTrigger, Modifier, 15.f, 750.f, 30.f, 30.f);
            m2.trigger = true;
            w.trigMut(m2).targetGroup = 2000;
            w.trigMut(m2).mvX = 0.f;
            w.trigMut(m2).mvY = -50.f;
            w.trigMut(m2).duration = 0.0f;
            w.objs.push_back(bT1);
            w.objs.push_back(bT2);
            w.objs.push_back(bC1);
            w.objs.push_back(bC2);
            w.objs.push_back(bT3);
            w.objs.push_back(f1);
            w.objs.push_back(f2);
            w.objs.push_back(f3);
            w.objs.push_back(m1);
            w.objs.push_back(m2);
            w.build();
            analyzeTriggers(w);
            w.build();
            Game g;
            setupGame(g, w);
            for (int i = 0; i < 40; ++i) stepTick(g, 0);
            float const dy1 = g.objByUid(1).getRealPosition().y - 300.f;
            float const dy2 = g.objByUid(2).getRealPosition().y - 400.f;
            float const dy3 = g.objByUid(5).getRealPosition().y - 450.f;
            check(std::fabs(dy1 - 50.f) < 1.0f && std::fabs(dy2 - (-50.f)) < 1.0f && std::fabs(dy3 - 50.f) < 1.0f,
                  "fnode : 64-bit key avoids collision for target >= 1000 and center >= 1000");
        }

        // shared area results : same as without sharing for other camera heights and moved lists
        {
            // 40 blocks and one move area centered on a block ; an object pushed far enough by moveDist leaves the area's cells
            auto makeAreaWorld = [&](World& w, double length, double moveDist) {
                w.levelName = "area_share";
                w.length = 3000.f;
                w.maxGameplayY = 2400.f;
                w.startX = 0.f;
                w.startY = 105.f;
                w.hasTriggerData = true;
                for (int i = 0; i < 40; ++i) {
                    Obj b = makeBlock(1 + i, 200.f + 30.f * static_cast<float>(i % 8), 600.f + 30.f * static_cast<float>(i / 8));
                    w.addGroup(b, 1);
                    if (i == 20) w.addGroup(b, 2);
                    w.objs.push_back(b);
                }
                Obj t = makeEffect(100, 3006, Modifier, 1.f, 1500.f, 30.f, 30.f);
                t.trigger = true;
                w.trigMut(t).targetGroup = 1;
                w.trigMut(t).centerGroup = 2;
                ExtProps ex;
                ex.kv = {{222, length}, {263, 1.0}, {264, 1.0}, {218, moveDist}, {231, 90.0}};
                t.ext = static_cast<int>(w.ext.size());
                w.ext.push_back(std::move(ex));
                w.objs.push_back(t);
                w.build();
                analyzeTriggers(w);
                w.build();
            };
            auto run = [](Game const& from, float camY, int noShare) {
                Game g = from;
                g.cam.py = camY;
                g_noShare = noShare;
                trigAreaActions(g, 1.0 / 240.0);
                g_noShare = 0;
                return g;
            };
            auto sameOffsets = [](Game const& a, Game const& b) {
                auto const& x = a.trig.areaOff().items;
                auto const& y = b.trig.areaOff().items;
                if (x.size() != y.size() || a.trig.areaMoved != b.trig.areaMoved) return false;
                for (size_t i = 0; i < x.size(); ++i)
                    if (x[i].first != y[i].first || std::memcmp(&x[i].second, &y[i].second, sizeof x[i].second) != 0) return false;
                return true;
            };
            auto splitHits = [] { return g_areaSplitStat[2].load(); };

            World wNear, wFar, wWide;
            makeAreaWorld(wNear, 150.0, 20.0);
            makeAreaWorld(wFar, 150.0, -300.0);
            makeAreaWorld(wWide, 5000.0, 20.0);
            Game near, far, wide;
            setupGame(near, wNear);
            setupGame(far, wFar);
            setupGame(wide, wWide);
            for (int i = 0; i < 4; ++i)
                for (Game* g : {&near, &far, &wide}) stepTick(*g, 0);
            for (Game* g : {&near, &far, &wide}) ++g->commandIndex;

            bool same = near.trig.areaMoved.size() >= 16;
            long const hits0 = splitHits();
            for (int i = 0; i < 700; ++i) {
                float const camY = static_cast<float>(i);
                Game const shared = run(near, camY, 0);
                if (i % 50 == 0) same = same && sameOffsets(shared, run(near, camY, 1));
            }
            check(same && splitHits() - hits0 == 699, "area share : one result for all the camera heights when no object needs the screen test");

            same = true;
            bool differs = false;
            Game const low = run(far, 0.f, 1);
            for (int i = 0; i < 60; ++i) {
                float const camY = 40.f * static_cast<float>(i);
                Game const ref = run(far, camY, 1);
                same = same && sameOffsets(run(far, camY, 0), ref) && sameOffsets(run(far, camY, 0), ref);
                differs = differs || !sameOffsets(ref, low);
            }
            check(same && differs, "area share : camera height kept in the key when an object depends on the screen test");

            // the split calls above must not have turned the memo of the single pass states off
            Game const first = run(wide, 0.f, 0);
            long const memoHits = g_areaMemoStat[0].load();
            check(sameOffsets(run(wide, 0.f, 0), first) && sameOffsets(run(wide, 0.f, 1), first) && g_areaMemoStat[0].load() == memoHits + 1,
                  "area share : single pass memo stays on after split states");

            // same state and list size, other objects (the player x decides which player objects are listed)
            Game a = first;
            Game b = first;
            a.trig.areaMoved.resize(20);
            b.trig.areaMoved.erase(b.trig.areaMoved.begin(), b.trig.areaMoved.end() - 20);
            auto cellsOf = [](Game const& g, int noShare) {
                std::vector<std::array<int, 5>> out;
                g_noShare = noShare;
                trigAreaCellsList(g, out, 0, 30, 0, 30);
                g_noShare = 0;
                return out;
            };
            auto const cellsA = cellsOf(a, 0);
            auto const cellsB = cellsOf(b, 0);
            check(cellsA.size() == 20 && cellsA != cellsB && cellsA == cellsOf(a, 1) && cellsB == cellsOf(b, 1) && cellsA == cellsOf(a, 0),
                  "area share : cell lists kept apart by the moved objects");
        }

        // 7. classOfState non-overlapping bits & makeKey/pruneLayer trigger-state diversity
        {
            World w;
            w.levelName = "key_cls";
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.hasRandom = true;
            w.hasTriggerData = true;
            w.objs.push_back(makeBlock(1, 100.f, 105.f));
            w.objs.push_back(makeBlock(2, 200.f, 105.f));
            w.build();
            Game a;
            setupGame(a, w);
            Game b = a;
            // Old collision: xBits=0x380 (<<20 sets bits 27..29) vs vBits=0x07 (<<27 sets bits 27..29)
            a.p1.x = 60.f * static_cast<float>(0x380);
            a.p1.yVelocity = -32.0; // vBits = 0
            b.p1.x = 0.f;
            b.p1.yVelocity = 2.0 * static_cast<double>(7 - 16); // vBits = 7
            uint64_t const clsA = classOfState(makeKey(a, 2.f, 0.5f), a);
            uint64_t const clsB = classOfState(makeKey(b, 2.f, 0.5f), b);
            check(clsA != clsB, "classOfState : xBits and vBits do not overlap");

            Game c = a;
            c.p1.holdingJump = !a.p1.holdingJump;
            Game d = a;
            d.p1.isGoingLeft = !a.p1.isGoingLeft;
            Game e = a;
            e.p1.playerSpeed = 1.6f;
            Game f = a;
            f.p1.playerSpeed = 1.8f;
            Game p2a = a;
            p2a.isDualMode = true;
            p2a.p2 = p2a.p1;
            Game p2b = p2a;
            p2b.p2.x += 120.f;
            check(classOfState(makeKey(a, 2.f, 0.5f), a) != classOfState(makeKey(c, 2.f, 0.5f), c) &&
                  classOfState(makeKey(a, 2.f, 0.5f), a) != classOfState(makeKey(d, 2.f, 0.5f), d) &&
                  classOfState(makeKey(e, 2.f, 0.5f), e) != classOfState(makeKey(f, 2.f, 0.5f), f) &&
                  classOfState(makeKey(p2a, 2.f, 0.5f), p2a) != classOfState(makeKey(p2b, 2.f, 0.5f), p2b),
                  "classOfState/makeKey : distinguishes hold, reverse, 4x vs custom speed, and P2 delta");

            // Check RNG & objState content hashing in makeKey (same count, different content)
            Game r1;
            setupGame(r1, w);
            Game r2 = r1;
            r2.rng ^= 12345u;
            Game o1 = r1;
            Game o2 = r1;
            o1.osMut(0).activated = true;
            o2.osMut(1).activated = true;
            check(!(makeKey(r1, 2.f, 0.5f) == makeKey(r2, 2.f, 0.5f)) &&
                  !(makeKey(o1, 2.f, 0.5f) == makeKey(o2, 2.f, 0.5f)),
                  "makeKey : folds RNG and hashes objState content (not just count)");

            // Check pruneLayer trigger-state diversity: 20 nodes with same physics/key but distinct item values
            SearchOptions sOpt;
            sOpt.beamWidth = 16;
            SearchRun sr(r1, sOpt, nullptr, {});
            sr.beamEff = 16;
            std::vector<Game> games(24);
            std::vector<Node> nodes(24);
            for (int i = 0; i < 24; ++i) {
                games[static_cast<size_t>(i)] = r1;
                games[static_cast<size_t>(i)].trig.w().items[77] = i;
                nodes[static_cast<size_t>(i)].g = &games[static_cast<size_t>(i)];
                nodes[static_cast<size_t>(i)].cost = i;
                nodes[static_cast<size_t>(i)].key = makeKey(games[static_cast<size_t>(i)], 2.f, 0.5f);
                nodes[static_cast<size_t>(i)].cls = classOfState(nodes[static_cast<size_t>(i)].key, games[static_cast<size_t>(i)]);
                nodes[static_cast<size_t>(i)].lin1 = 0;
                sr.liveNext.push_back(&nodes[static_cast<size_t>(i)]);
            }
            sr.pruneLayer();
            int distinctItems = 0;
            std::set<int> seenItems;
            for (Node* n : sr.liveNext) seenItems.insert(trigItemValue(*n->g, 77));
            distinctItems = static_cast<int>(seenItems.size());
            check(static_cast<int>(sr.liveNext.size()) == 16 && distinctItems >= 8,
                  "pruneLayer : preserves distinct item trigger states in tail diversity");
        }

        // 8. 2P search with independent P1/P2 clicks separated by < minPressGap ticks
        {
            // Two Waves in 2P dual: P1 is in a diagonal corridor that forces a single press at t~100,
            // P2 is in a diagonal corridor that forces a single press at t~104 (4 ticks later, < minPressGap=20).
            World w;
            w.levelName = "dual_indep_gap";
            w.length = 660.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 300.f;
            w.startMode = 4;  // Wave
            w.startSpeed = 4; // 1.6x
            w.twoPlayer = true;
            w.objs.push_back(makeEffect(1, 286, DualPortal, 120.f, 300.f, 30.f, 300.f));
            int uid = 10;
            for (int i = 0; i < 30; ++i) w.objs.push_back(makeBlock(uid++, 15.f + 30.f * i, 700.f));
            w.build();
            Game ref;
            setupGame(ref, w);
            // P1 presses at t=100..124, P2 presses at t=110..134 (cross-gap = 10 ticks < minPressGap=20,
            // and even with +-3 tick corner slack: latest P1=103 vs earliest P2=107 cannot press simultaneously,
            // and earliest P1=97 vs latest P2=113 is 16 < 20 so shared lastPress cannot solve it!)
            auto ref2P = [](int t) -> uint8_t {
                uint8_t b = 0;
                if (t >= 100 && t < 125) b |= 1;
                if (t >= 110 && t < 135) b |= 2;
                return b;
            };
            std::vector<Rect> p1Rects(145), p2Rects(145);
            for (int t = 0; t < 145; ++t) {
                stepTick(ref, ref2P(t));
                p1Rects[static_cast<size_t>(t)] = playerRect(ref.p1);
                p2Rects[static_cast<size_t>(t)] = playerRect(ref.p2);
            }
            // Seal floor/ceiling across [0..250] for P1 and [250..700] for P2 so search cannot bypass the tunnels
            auto wallAround = [&](std::vector<Rect> const& rs, int t0, int t1, float yMinBound, float yMaxBound) {
                for (int t = t0; t <= t1; ++t) {
                    float lo = 1e30f;
                    float hi = -1e30f;
                    for (int k = std::max(0, t - 3); k <= std::min(static_cast<int>(rs.size()) - 1, t + 3); ++k) {
                        lo = std::min(lo, rs[static_cast<size_t>(k)].y);
                        hi = std::max(hi, rs[static_cast<size_t>(k)].y + rs[static_cast<size_t>(k)].h);
                    }
                    float const cx = rs[static_cast<size_t>(t)].x + rs[static_cast<size_t>(t)].w * 0.5f;
                    float const botTop = lo - 1.5f;
                    float const topBot = hi + 1.5f;
                    if (botTop > yMinBound)
                        w.objs.push_back(makeBlock(uid++, cx, 0.5f * (yMinBound + botTop), Hazard, 2.5f, botTop - yMinBound));
                    if (yMaxBound > topBot)
                        w.objs.push_back(makeBlock(uid++, cx, 0.5f * (topBot + yMaxBound), Hazard, 2.5f, yMaxBound - topBot));
                }
            };
            wallAround(p1Rects, 92, 122, 0.f, 250.f);
            wallAround(p2Rects, 102, 132, 250.f, 700.f);
            // Touch-triggered ToggleTriggers force visiting BOTH P1's lower tunnel and P2's upper tunnel!
            auto addGateWall = [&](short grp, float touchX, float touchY, float wallX) {
                Obj trig = makeEffect(uid++, ObjId::ToggleTrigger, Modifier, touchX, touchY, 18.f, 18.f);
                trig.trigger = true;
                trig.touchTriggered = true;
                w.trigMut(trig).targetGroup = grp;
                w.objs.push_back(trig);
                Obj wall = makeBlock(uid++, wallX, 350.f, Hazard, 10.f, 700.f);
                w.addGroup(wall, grp);
                w.objs.push_back(wall);
            };
            w.hasTriggerData = true;
            addGateWall(1, p1Rects[105].x + 5.f, p1Rects[105].y + 5.f, p1Rects[115].x + 20.f);
            addGateWall(2, p2Rects[108].x + 5.f, p2Rects[108].y + 5.f, p2Rects[118].x + 20.f);
            // Put a divider strictly between P1 and P2 across t=60..100 so P2 cannot drop into P1's tunnel
            for (int t = 60; t <= 100; ++t) {
                float const p1Top = p1Rects[static_cast<size_t>(t)].y + p1Rects[static_cast<size_t>(t)].h;
                float const p2Bot = p2Rects[static_cast<size_t>(t)].y;
                if (p2Bot > p1Top + 16.f) {
                    float const cx = p1Rects[static_cast<size_t>(t)].x + p1Rects[static_cast<size_t>(t)].w * 0.5f;
                    float const lo = p1Top + 6.f;
                    float const hi = p2Bot - 6.f;
                    w.objs.push_back(makeBlock(uid++, cx, 0.5f * (lo + hi), Hazard, 2.5f, hi - lo));
                }
            }
            w.build();
            analyzeTriggers(w);
            w.build();
            Game start;
            setupGame(start, w);
            Game refCheck = start;
            for (int t = 0; t < 400 && !refCheck.died && !refCheck.completed; ++t) stepTick(refCheck, ref2P(t));
            SearchOptions opt;
            opt.threads = 1;
            opt.beamWidth = 150;
            opt.minPressGap = 20;
            opt.maxSteps = 5'000'000;
            SearchResult r = searchPath(start, opt);
            Game replay = start;
            for (uint8_t b : r.inputs) {
                stepTick(replay, b);
                if (replay.died || replay.completed) break;
            }
            int lastP1 = -1000;
            int lastP2 = -1000;
            int minCrossGap = 1000;
            uint8_t prev = 0;
            for (int t = 0; t < static_cast<int>(r.inputs.size()); ++t) {
                uint8_t const b = r.inputs[static_cast<size_t>(t)];
                bool const p1 = (b & 1) && !(prev & 1);
                bool const p2 = (b & 2) && !(prev & 2);
                if (p1 && lastP2 >= 0) minCrossGap = std::min(minCrossGap, t - lastP2);
                if (p2 && lastP1 >= 0) minCrossGap = std::min(minCrossGap, t - lastP1);
                if (p1 && p2) minCrossGap = 0;
                if (p1) lastP1 = t;
                if (p2) lastP2 = t;
                prev = b;
            }
            std::printf("    2P indep search: refOk=%d (dead=%d uid=%d t=%d) dualAt100=%d %s, %zu ticks, minCrossGap=%d, widenings=%d\n",
                        (!refCheck.died && refCheck.completed) ? 1 : 0, refCheck.died ? 1 : 0, refCheck.killerUid,
                        refCheck.tick, ref.isDualMode ? 1 : 0,
                        r.success ? "OK" : r.why.c_str(), r.inputs.size(), minCrossGap, r.stats.widenings);
            {
                std::printf("    2P p1 presses:");
                uint8_t pv = 0;
                for (int t = 0; t < static_cast<int>(r.inputs.size()); ++t) {
                    uint8_t const b = r.inputs[static_cast<size_t>(t)];
                    if ((b & 1) && !(pv & 1)) std::printf(" %d", t);
                    pv = b;
                }
                std::printf(" | p2 presses:");
                pv = 0;
                for (int t = 0; t < static_cast<int>(r.inputs.size()); ++t) {
                    uint8_t const b = r.inputs[static_cast<size_t>(t)];
                    if ((b & 2) && !(pv & 2)) std::printf(" %d", t);
                    pv = b;
                }
                std::printf("\n");
            }
            check(!refCheck.died && refCheck.completed && r.success && !replay.died && replay.completed &&
                  minCrossGap < opt.minPressGap && r.stats.widenings == 0,
                  "2P search : independent P1/P2 cooldowns solve clicks separated by < minPressGap on rung 0");
        }

        // 9. High-CPS gap=1 backoff search (synthetic level requiring 2-tick gap clicks)
        {
            World w;
            w.levelName = "high_cps_backoff";
            w.length = 660.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 300.f;
            w.startSpeed = 4; // 1.6x
            w.startMode = 4;  // Wave
            w.build();
            Game ref;
            setupGame(ref, w);
            int uid = 1;
            // Alternate 1,0,1,0 across ticks 10..39 so the Wave oscillates cleanly inside [minY, maxY]
            // before, during, and after the horizontal tunnel [x(20), x(27)] (forces press gap = 2 ticks!)
            auto refAct = [](int t) -> uint8_t { return (t >= 10 && t <= 39 && (t % 2 == 0)) ? 1 : 0; };
            float minY = 1e30f;
            float maxY = -1e30f;
            float x0 = 0.f;
            float x1 = 0.f;
            for (int t = 0; t <= 40; ++t) {
                stepTick(ref, refAct(t));
                if (t >= 12 && t <= 38) {
                    Rect const r = playerRect(ref.p1);
                    if (t == 20) x0 = r.x;
                    if (t == 27) x1 = r.x + r.w;
                    minY = std::min(minY, r.y);
                    maxY = std::max(maxY, r.y + r.h);
                }
            }
            // Full-height floor (0..minY-0.5) and ceiling (maxY+0.5..900) walls across [x0, x1] so search cannot fly around!
            float const wLen = x1 - x0;
            float const cx = 0.5f * (x0 + x1);
            float const botTop = minY - 0.5f;
            float const topBot = maxY + 0.5f;
            w.objs.push_back(makeBlock(uid++, cx, 0.5f * botTop, Hazard, wLen, botTop));
            w.objs.push_back(makeBlock(uid++, cx, 0.5f * (topBot + 900.f), Hazard, wLen, 900.f - topBot));
            w.build();

            Game start;
            setupGame(start, w);
            Game refCheck = start;
            for (int t = 0; t < 400 && !refCheck.died && !refCheck.completed; ++t) stepTick(refCheck, refAct(t));
            SearchOptions opt;
            opt.threads = 1;
            opt.beamWidth = 64;
            opt.minPressGap = 20;
            opt.maxSteps = 5'000'000;
            opt.maxCps = 0;
            opt.maxRate = 0.0;
            SearchResult r = searchPath(start, opt);
            int minPressGapSeen = 10000;
            int lastP = -10000;
            uint8_t prev = 0;
            for (int t = 0; t < static_cast<int>(r.inputs.size()); ++t) {
                uint8_t const b = r.inputs[static_cast<size_t>(t)];
                if ((b & 1) && !(prev & 1)) {
                    if (lastP >= 0) minPressGapSeen = std::min(minPressGapSeen, t - lastP);
                    lastP = t;
                }
                prev = b;
            }
            Game replay = start;
            for (uint8_t b : r.inputs) {
                stepTick(replay, b);
                if (replay.died || replay.completed) break;
            }
            std::printf("    high-CPS search: refOk=%d (dead=%d uid=%d t=%d), %s, %zu ticks, presses=%d, minGapSeen=%d, widenings=%d\n",
                        (!refCheck.died && refCheck.completed) ? 1 : 0, refCheck.died ? 1 : 0, refCheck.killerUid,
                        refCheck.tick, r.success ? "OK" : r.why.c_str(), r.inputs.size(), r.presses,
                        minPressGapSeen, r.stats.widenings);
            check(!refCheck.died && refCheck.completed && r.success && !replay.died && replay.completed &&
                  minPressGapSeen <= 2 && r.stats.widenings > 0,
                  "backoff : deep rungs drop press gap below rung-0 limit to solve high-CPS sequence");
        }

        // 10. robustifyPlan strict okFinal (samePhys enforced)
        {
            World w;
            w.levelName = "robust_strict";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.startMode = 1; // Ship: moving a press changes final y/yv unless it converges
            w.build();
            Game start;
            setupGame(start, w);
            std::vector<uint8_t> inputs(120, 0);
            for (int t = 20; t < 35; ++t) inputs[static_cast<size_t>(t)] = 1;
            RobustOptions ro;
            ro.apply = true;
            ro.maxShift = 4;
            ro.settle = 20;
            ro.minPressGap = 4;
            RobustReport rep;
            std::vector<uint8_t> out = robustifyPlan(start, inputs, ro, &rep);
            // A ship plan that stops mid-air cannot keep exact samePhys when shifted; verify robustifyPlan either
            // leaves it unchanged (moved == 0) or preserves exact final physics if it moved anything
            Game orig = start;
            Game resG = start;
            for (uint8_t b : inputs) stepTick(orig, b);
            for (uint8_t b : out) stepTick(resG, b);
            bool const sameEnd = orig.p1.x == resG.p1.x && orig.p1.y == resG.p1.y &&
                                 orig.p1.yVelocity == resG.p1.yVelocity && !resG.died;
            check(rep.validated && sameEnd,
                  "robustifyPlan : enforces strict samePhys on final state (never silently diverges)");

            // Also verify a cube jump over a spike that lands back on the ground DOES converge & center
            World wc;
            wc.levelName = "robust_cube";
            wc.length = 1200.f;
            wc.maxGameplayY = 2400.f;
            wc.startX = 0.f;
            wc.startY = 105.f;
            Obj sp = makeBlock(1, 500.f, 105.f, Hazard, 6.f, 12.f);
            sp.id = 8;
            wc.objs.push_back(sp);
            wc.build();
            Game gc;
            setupGame(gc, wc);
            // Find exact jump window near spike
            std::vector<uint8_t> cubePlan(500, 0);
            int jumpTick = -1;
            for (int t = 280; t < 400; ++t) {
                Game probe = gc;
                for (int k = 0; k < 500; ++k) {
                    stepTick(probe, k >= t && k < t + 10 ? 1 : 0);
                    if (probe.died) break;
                }
                if (!probe.died) {
                    jumpTick = t;
                    break;
                }
            }
            if (jumpTick >= 0) {
                for (int k = jumpTick; k < jumpTick + 10; ++k) cubePlan[static_cast<size_t>(k)] = 1;
                RobustOptions roc;
                roc.apply = true;
                roc.maxShift = 16;
                roc.settle = 90;
                roc.minPressGap = 4;
                RobustReport repc;
                std::vector<uint8_t> outc = robustifyPlan(gc, cubePlan, roc, &repc);
                Game oC = gc;
                Game rC = gc;
                for (uint8_t b : cubePlan) stepTick(oC, b);
                for (uint8_t b : outc) stepTick(rC, b);
                check(repc.validated && repc.moved > 0 && !rC.died && oC.p1.y == rC.p1.y && oC.p1.yVelocity == rC.p1.yVelocity,
                      "robustifyPlan : centers edge cube jump and validates identical final physics");
            } else {
                check(false, "robustifyPlan : setup failed to find valid cube jump");
            }
        }

        // group offset cache: two worlds and sibling states taking turns on one thread read the same positions with and
        // without the cache
        {
            auto makeMoveWorld = [](bool lockToPlayer) {
                World w;
                w.length = 1500.f;
                w.maxGameplayY = 2400.f;
                w.startX = 0.f;
                w.startY = 105.f;
                w.hasTriggerData = true;
                for (int group = 1; group <= 2; ++group) {
                    Obj move = makeEffect(group, ObjId::MoveTrigger, Modifier, 60.f, 700.f + 30.f * static_cast<float>(group), 30.f, 30.f);
                    move.trigger = true;
                    auto& params = w.trigMut(move);
                    params.targetGroup = group;
                    params.duration = 3.f;
                    params.mvY = lockToPlayer ? 20.f : 60.f;
                    if (group == 1 && lockToPlayer) {
                        move.tflags |= Obj::TF_LockPY;
                        params.moveModY = 1.f;
                    }
                    w.objs.push_back(move);
                }
                for (int i = 0; i < 3; ++i) {
                    Obj block = makeBlock(10 + i, 300.f + 60.f * static_cast<float>(i), 400.f);
                    if (i != 1) w.addGroup(block, 1);
                    if (i != 0) w.addGroup(block, 2);
                    w.objs.push_back(block);
                }
                w.objs.push_back(makeBlock(20, 600.f, 105.f, Hazard));
                w.build();
                analyzeTriggers(w);
                w.build();
                return w;
            };
            World const worlds[] = {makeMoveWorld(true), makeMoveWorld(false)};
            Game games[2][2];
            for (int k = 0; k < 2; ++k) {
                setupGame(games[k][0], worlds[k]);
                games[k][1] = games[k][0];
            }
            bool samePos = true;
            bool playerPart = false;
            bool sharedVer = false;
            for (int t = 0; t < 300; ++t) {
                for (auto& siblings : games) {
                    stepTick(siblings[0], 0);
                    stepTick(siblings[1], t >= 80 && t < 90);
                }
                for (int pass = 0; pass < 2; ++pass)
                    for (int sibling = 0; sibling < 2; ++sibling)
                        for (auto const& siblings : games) {
                            Game const& g = siblings[sibling];
                            for (int idx = 0; idx < static_cast<int>(g.world->objs.size()); ++idx) {
                                double x, y, cachedX, cachedY;
                                trigRealPos(g, idx, x, y);
                                bool prev;
                                trigPosCacheScopeBegin(prev);
                                trigRealPos(g, idx, cachedX, cachedY);
                                trigPosCacheScopeEnd(prev);
                                if (x != cachedX || y != cachedY) samePos = false;
                            }
                        }
                auto& a = games[0][0];
                auto& b = games[0][1];
                if (a.trig.r().M().pset) playerPart = true;
                if (a.trig.r().M().ver == b.trig.r().M().ver &&
                    a.objByUid(10).getRealPosition().y != b.objByUid(10).getRealPosition().y)
                    sharedVer = true;
            }
            check(playerPart && sharedVer, "position cache : siblings share a motion version with different player offsets");
            check(samePos, "position cache : same positions with and without the cache");

            auto solve = [&](int k) {
                Game g;
                setupGame(g, worlds[k]);
                SearchOptions so;
                so.beamWidth = 40;
                so.maxSteps = 30'000'000;
                so.maxTicks = 40000;
                so.threads = 1;
                return searchPath(g, so);
            };
            SearchResult first[2] = {solve(0), solve(1)};
            bool sameSolve = first[0].success && first[1].success;
            for (int k = 0; k < 2; ++k) {
                SearchResult fresh;
                std::thread([&] { fresh = solve(k); }).join();
                if (solve(k).inputs != first[k].inputs || fresh.inputs != first[k].inputs) sameSolve = false;
            }
            check(sameSolve, "position cache : solving two worlds in turn on one thread changes no result");
        }

        return check.failures;
    }

    // "apsim synthdeath": tests OnDeath (1812), ItemPersist (3641) items/timers, delayed post-death spawn settle,
    // Stop (1616) on 1812, direct-solve preference, trap avoidance, and two-phase solve + replay.
    int cmdSynthDeath() {
        Checks check;
        auto finishWorld = [](World& w) {
            w.build();
            analyzeTriggers(w);
            w.build();
        };
        auto addPersist = [&](World& w, int uid, float x, int item, bool isTimer = false) {
            Obj p = makeEffect(uid, ObjId::PersistentItemTrigger, Modifier, x, 300.f, 30.f, 30.f);
            p.trigger = true;
            w.trigMut(p).itemID = item;
            ExtProps ex;
            ex.kv.push_back({491, 1.0});
            if (isTimer) ex.kv.push_back({494, 1.0});
            p.ext = static_cast<int>(w.ext.size());
            w.ext.push_back(std::move(ex));
            w.objs.push_back(p);
        };
        auto addPickup = [&](World& w, int uid, float x, int item, int count, int group, bool spawn = true, bool overrideVal = true) {
            Obj p = makeEffect(uid, ObjId::PickupTrigger, Modifier, x, 300.f, 30.f, 30.f);
            p.trigger = true;
            p.spawnTriggered = spawn;
            if (overrideVal) p.tflags |= Obj::TF_CountOverride;
            w.trigMut(p).itemID = item;
            w.trigMut(p).count = count;
            if (group > 0) w.addGroup(p, group);
            w.objs.push_back(p);
        };
        auto addOnDeath = [&](World& w, int uid, float x, float y, int tgt, bool touch = false, bool spawn = false, int group = 0) {
            Obj d = makeEffect(uid, 1812, Modifier, x, y, 30.f, 30.f);
            d.trigger = true;
            d.touchTriggered = touch;
            d.spawnTriggered = spawn;
            d.tflags |= Obj::TF_ActivateGroup;
            w.trigMut(d).targetGroup = tgt;
            if (group > 0) w.addGroup(d, group);
            w.objs.push_back(d);
        };
        auto addInstantCount = [&](World& w, int uid, float x, int item, int count, int tgt, bool activate) {
            Obj c = makeEffect(uid, 1811, Modifier, x, 300.f, 30.f, 30.f);
            c.trigger = true;
            if (activate) c.tflags |= Obj::TF_ActivateGroup;
            w.trigMut(c).itemID = item;
            w.trigMut(c).count = count;
            w.trigMut(c).targetGroup = tgt;
            w.objs.push_back(c);
        };
        auto addBlockingWall = [&](World& w, int& nextUid, float x, int group) {
            for (float y = 105.f; y <= 615.f; y += 30.f) {
                Obj b = makeBlock(nextUid++, x, y, Solid, 30.f, 30.f);
                w.addGroup(b, group);
                w.objs.push_back(b);
            }
        };

        // 1. Instant-death gimmick: 1812 armed at x=20 -> die on wall g=10 -> sets persistent item 1=1 -> unlocks Attempt 2
        {
            World w;
            w.levelName = "death_instant";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1);
            addInstantCount(w, uid++, -50.f, 1, 1, 10, false);
            addOnDeath(w, uid++, 20.f, 300.f, 20);
            addPickup(w, uid++, 40.f, 1, 1, 20, true);
            addBlockingWall(w, uid, 220.f, 10);
            finishWorld(w);

            DeathGimmickInfo const info = detectDeathGimmick(w);
            check(info.hasOnDeath && info.hasPersistent && info.hasDeathPersistentChain && info.hasGate,
                  "death1812 : detectDeathGimmick identifies chain and gate");

            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.beamWidth = 100;
            opt.maxSteps = 500'000;
            opt.threads = 1;
            SearchResult const r = solveWithDeathGimmick(g, opt);
            check(r.success && r.hasSetup && r.attempts == 2,
                  "death1812 : instant-death gimmick solves in 2 attempts");

            Game g1;
            setupGame(g1, w);
            for (uint8_t b : r.setupInputs) {
                stepTick(g1, b);
                if (g1.died || g1.completed) break;
            }
            CarryOverState const co = captureCarryOver(g1, true);
            bool hasItem1 = false;
            for (auto const& e : co.items)
                if (e.first == 1 && e.second == 1) hasItem1 = true;
            Game g2;
            setupGame(g2, w);
            resetGameWithCarryOver(g2, co);
            for (uint8_t b : r.inputs) {
                stepTick(g2, b);
                if (g2.died || g2.completed) break;
            }
            check(g1.died && hasItem1 && !g2.died && g2.completed,
                  "death1812 : instant-death two-attempt replay verifies dead=1 carry-over then complete=1");
        }

        // 2. Reach-trigger-then-die gimmick + non-persistent item reset
        {
            World w;
            w.levelName = "death_reach";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1);
            addInstantCount(w, uid++, -50.f, 1, 1, 10, false);
            addPickup(w, uid++, 30.f, 9, 7, 0, false);
            addOnDeath(w, uid++, 70.f, 165.f, 20, true, false);
            addPickup(w, uid++, 120.f, 1, 1, 20, true);
            addBlockingWall(w, uid, 280.f, 10);
            finishWorld(w);

            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.beamWidth = 120;
            opt.maxSteps = 500'000;
            opt.threads = 1;
            SearchResult const r = solveWithDeathGimmick(g, opt);
            check(r.success && r.hasSetup && r.attempts == 2,
                  "death1812 : reach-trigger-then-die gimmick solves in 2 attempts");

            Game g1;
            setupGame(g1, w);
            for (uint8_t b : r.setupInputs) {
                stepTick(g1, b);
                if (g1.died || g1.completed) break;
            }
            CarryOverState const co = captureCarryOver(g1, true);
            bool item9Reset = true;
            for (auto const& e : co.items)
                if (e.first == 9) item9Reset = false;
            Game g2;
            setupGame(g2, w);
            resetGameWithCarryOver(g2, co);
            for (uint8_t b : r.inputs) {
                stepTick(g2, b);
                if (g2.died || g2.completed) break;
            }
            check(g1.died && item9Reset && !g2.died && g2.completed,
                  "death1812 : reach-trigger replay drops non-persistent item 9 and completes Attempt 2");
        }

        // 3. Stop trigger (1616) suppresses an armed 1812 on death
        {
            World w;
            w.levelName = "death_stop";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1);
            addOnDeath(w, uid++, 20.f, 300.f, 20, false, false, 30);
            addPickup(w, uid++, 30.f, 1, 1, 20, true);
            Obj st = makeEffect(uid++, 1616, Modifier, 80.f, 300.f, 30.f, 30.f);
            st.trigger = true;
            w.trigMut(st).targetGroup = 30;
            w.trigMut(st).stopCmd = 0;
            w.objs.push_back(st);
            w.objs.push_back(makeBlock(uid++, 180.f, 105.f, Hazard, 30.f, 30.f));
            finishWorld(w);

            Game g;
            setupGame(g, w);
            for (int t = 0; t < 400 && !g.died; ++t) stepTick(g, 0);
            CarryOverState const co = captureCarryOver(g, true);
            check(g.died && co.items.empty(), "death1812 : Stop trigger (1616) suppresses armed OnDeath trigger");
        }

        // 3b. Stop / pause / resume of a group reaches every kind of running action, same as controlling each member by uid
        {
            World w;
            w.levelName = "stop_kinds";
            w.length = 1200.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int const stopped = 7;
            int const bystander = 8;
            int const sameBit = stopped + 4096;
            for (int uid : {stopped, bystander, sameBit}) {
                Obj o = makeEffect(uid, 1812, Modifier, 5000.f, 300.f, 30.f, 30.f);
                o.trigger = true;
                w.trigMut(o).targetGroup = 20;
                if (uid == stopped) w.addGroup(o, 30);
                w.objs.push_back(o);
            }
            finishWorld(w);
            w.advDefs.clear();
            for (size_t i = 0; i < w.objs.size(); ++i) {
                World::AdvDef def;
                def.idx = static_cast<int>(i);
                w.advDefs.push_back(def);
            }
            auto entry = [](auto value, int uid) {
                value.uid = uid;
                value.control = 0;
                return value;
            };
            using Add = std::function<void(Game&, int)>;
            std::pair<char const*, Add> const kinds[] = {
                    {"commands", [&](Game& g, int i) { g.trig.w().Mw().cmds.push_back(entry(GroupCmd{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"rotations", [&](Game& g, int i) { g.trig.w().Mw().drots.push_back(entry(DynRot{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"advanced follows", [&](Game& g, int i) { AdvInst a; a.def = i; g.trig.w().Mw().advs.push_back(a); }},
                    {"spawns", [&](Game& g, int i) { g.trig.w().spawnQueue.push_back(entry(SpawnAction{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"counts", [&](Game& g, int i) { g.trig.w().counts.push_back(entry(CountAction{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"timers", [&](Game& g, int i) { g.trig.w().timers.push_back(entry(TimerItem{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"time events", [&](Game& g, int i) { g.trig.w().timeEvents.push_back(entry(TimeEvent{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"event listeners", [&](Game& g, int i) { g.trig.w().events[1].push_back(entry(EventListener{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"collisions", [&](Game& g, int i) { g.trig.w().collisions.push_back(entry(CollisionAction{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"touches", [&](Game& g, int i) { g.trig.w().touches.push_back(entry(TouchAction{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"deaths", [&](Game& g, int i) { g.trig.w().deaths.push_back(entry(DeathAction{}, w.objs[static_cast<size_t>(i)].uid)); }},
                    {"tweens", [&](Game& g, int i) { g.trig.tweens[i] = entry(Tween{}, w.objs[static_cast<size_t>(i)].uid); }}};
            for (auto const& [name, add] : kinds) {
                Game byGroup;
                setupGame(byGroup, w);
                for (int i = 0; i < 3; ++i) add(byGroup, i);
                Game byUid = byGroup;
                bool ok = true;
                for (int cmd : {1, 2, 0}) {
                    uint32_t const before = trigHash(byGroup);
                    trigger_impl::controlTriggersInGroup(byGroup, 30, cmd);
                    trigger_impl::controlCommands(byUid, stopped, -1, cmd);
                    ok = ok && trigHash(byGroup) == trigHash(byUid) && (cmd == 2 || trigHash(byGroup) != before);
                }
                check(ok, (std::string("stop1616 : group control reaches ") + name).c_str());
            }
        }

        // 4. Delayed SpawnTrigger from 1812: 0.15s settles before resetLevel; 1.5s does not
        {
            auto runDelay = [&](float delaySec) -> CarryOverState {
                World w;
                w.levelName = "death_delay";
                w.length = 1200.f;
                w.maxGameplayY = 2400.f;
                w.startX = 0.f;
                w.startY = 105.f;
                w.enable22 = true;
                w.hasTriggerData = true;
                int uid = 1;
                addPersist(w, uid++, -100.f, 1);
                addOnDeath(w, uid++, 20.f, 300.f, 20);
                Obj sp = makeEffect(uid++, 1268, Modifier, 40.f, 300.f, 30.f, 30.f);
                sp.trigger = true;
                sp.spawnTriggered = true;
                w.trigMut(sp).targetGroup = 21;
                w.trigMut(sp).spawnDelay = delaySec;
                w.addGroup(sp, 20);
                w.objs.push_back(sp);
                addPickup(w, uid++, 60.f, 1, 5, 21, true);
                w.objs.push_back(makeBlock(uid++, 150.f, 105.f, Hazard, 30.f, 30.f));
                finishWorld(w);
                Game g;
                setupGame(g, w);
                for (int t = 0; t < 400 && !g.died; ++t) stepTick(g, 0);
                return captureCarryOver(g, true);
            };
            CarryOverState const fast = runDelay(0.15f);
            CarryOverState const slow = runDelay(1.50f);
            bool fastOk = false;
            for (auto const& e : fast.items)
                if (e.first == 1 && e.second == 5) fastOk = true;
            check(fastOk && slow.items.empty(),
                  "death1812 : post-death spawn settle runs 0.15s delay and skips 1.50s delay");
        }

        // 5. Persistent timer (3641 key 494=1) carries over; non-persistent timer resets
        {
            World w;
            w.levelName = "death_timer";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1, true);
            auto addTimer = [&](float x, int id, double startVal) {
                Obj tm = makeEffect(uid++, ObjId::TimeTrigger, Modifier, x, 300.f, 30.f, 30.f);
                tm.trigger = true;
                w.trigMut(tm).itemID = id;
                ExtProps ex;
                ex.kv.push_back({467, startVal});
                ex.kv.push_back({470, 1.0});
                ex.kv.push_back({471, 1.0});
                tm.ext = static_cast<int>(w.ext.size());
                w.ext.push_back(std::move(ex));
                w.objs.push_back(tm);
            };
            addTimer(50.f, 1, 3.25);
            addTimer(60.f, 2, 9.5);
            w.objs.push_back(makeBlock(uid++, 150.f, 105.f, Hazard, 30.f, 30.f));
            finishWorld(w);

            Game g1;
            setupGame(g1, w);
            for (int t = 0; t < 400 && !g1.died; ++t) stepTick(g1, 0);
            CarryOverState const co = captureCarryOver(g1, true);
            Game g2;
            setupGame(g2, w);
            resetGameWithCarryOver(g2, co);
            bool hasT1 = false, hasT2 = false;
            for (auto const& tm : g2.trig.r().timers) {
                if (tm.id == 1 && std::fabs(tm.time - 3.25) < 1e-6) hasT1 = true;
                if (tm.id == 2) hasT2 = true;
            }
            check(g1.died && hasT1 && !hasT2,
                  "death3641 : persistent timer carries across reset while non-persistent timer resets");
        }

        // 6. Direct-solve preference when Attempt 1 is already solvable despite 1812 + persistent item
        {
            World w;
            w.levelName = "death_direct";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1);
            addOnDeath(w, uid++, 20.f, 300.f, 20);
            addPickup(w, uid++, 30.f, 1, 1, 20, true);
            addInstantCount(w, uid++, -50.f, 1, 1, 10, false);
            w.objs.push_back(makeBlock(uid++, 220.f, 105.f, Hazard, 30.f, 30.f));
            finishWorld(w);

            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.beamWidth = 100;
            opt.maxSteps = 500'000;
            opt.threads = 1;
            SearchResult const r = solveWithDeathGimmick(g, opt);
            check(r.success && !r.hasSetup && r.attempts == 1,
                  "death1812 : prefers direct 1-attempt solve when level is solvable without dying");
        }

        // 7. Trap vs unlock 1812: straight hold=0 triggers trap item 2 (no unlock); jumping touches unlock 1812 (item 1)
        {
            World w;
            w.levelName = "death_trap_vs_unlock";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1);
            addPersist(w, uid++, -90.f, 2);
            addInstantCount(w, uid++, -50.f, 1, 1, 10, false);
            addOnDeath(w, uid++, 40.f, 105.f, 21, true, false);
            addPickup(w, uid++, 45.f, 2, 1, 21, true);
            addOnDeath(w, uid++, 70.f, 165.f, 20, true, false);
            addPickup(w, uid++, 115.f, 1, 1, 20, true);
            addBlockingWall(w, uid, 280.f, 10);
            finishWorld(w);

            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.beamWidth = 120;
            opt.maxSteps = 500'000;
            opt.threads = 1;
            SearchResult const r = solveWithDeathGimmick(g, opt);
            bool pickedUnlock = false;
            for (auto const& e : r.carryOver.items)
                if (e.first == 1 && e.second == 1) pickedUnlock = true;
            check(r.success && r.hasSetup && r.attempts == 2 && pickedUnlock,
                  "death1812 : selects unlocking CarryOverState over trap OnDeath state");
        }

        // 8. FlexVec shrink-then-copy-inline regression test (prevents heap buffer overflow on Arena slot reuse)
        {
            FlexVec<int, 8> shrunk;
            for (int i = 0; i < 12; ++i) shrunk.push_back(i + 1);
            while (shrunk.size() > 6) shrunk.eraseAt(shrunk.size() - 1);
            FlexVec<int, 8> dst;
            dst = shrunk; // previously allocated heap[6] with cap=6
            FlexVec<int, 8> inlineFull;
            for (int i = 0; i < 8; ++i) inlineFull.push_back(100 + i);
            dst = inlineFull; // previously wrote 8 ints into heap[6]
            bool ok = dst.size() == 8;
            for (int i = 0; ok && i < 8; ++i)
                if (dst[i] != 100 + i) ok = false;
            FlexVec<int, 8> copied(shrunk);
            copied = inlineFull;
            ok = ok && copied.size() == 8;
            for (int i = 0; ok && i < 8; ++i)
                if (copied[i] != 100 + i) ok = false;
            check(ok, "flexvec : inline copy over shrunk heap buffer preserves bounds and values");
        }

        // 9. Low-TPS default minPressGap scaling (60 TPS scales 8 -> 2 so rapid clicks work on rung 0)
        {
            World w;
            w.levelName = "tps_gap_60";
            w.length = 500.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.hasTriggerData = true;
            w.setTps(60.0);
            int uid = 1;
            // Force a 2-tick release-and-press window at 60 TPS (widenings=0 proves rung 0 scaled gap 8 -> 2).
            Obj orb = makeEffect(uid++, 84, GravityRing, 180.f, 155.f, 36.f, 36.f);
            orb.touchTriggered = true;
            w.objs.push_back(orb);
            w.objs.push_back(makeBlock(uid++, 240.f, 105.f, Hazard, 30.f, 30.f));
            finishWorld(w);

            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.tps = 60.0;
            opt.beamWidth = 100;
            opt.maxSteps = 2'500'000;
            opt.threads = 1;
            opt.scalePressGap = true;
            SearchResult const r = searchPath(g, opt);
            check(r.success, "tps_gap : 60 TPS search succeeds with scaled default minPressGap");
        }

        // 10. High-TPS quantization scaling (4000 TPS): rung 0 stays coarse (quantY=2.0), retries scale by tpsFineScale
        {
            World w;
            w.levelName = "tps_quant_4000";
            w.length = 260.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.hasTriggerData = true;
            w.setTps(4000.0);
            int uid = 1;
            // Tight jump corridor requiring precise timing at 4000 TPS (dy/tick ~ 0.11 units << quantY=2.0).
            // Place a low floor spike and a low overhead ceiling leaving a tiny jump window right after x=20.
            w.objs.push_back(makeBlock(uid++, 42.f, 102.f, Hazard, 6.f, 18.f));
            w.objs.push_back(makeBlock(uid++, 36.f, 142.f, Hazard, 6.f, 18.f));
            finishWorld(w);

            Game g;
            setupGame(g, w);
            // Verify there is at least one passing single-press timing at 4000 TPS.
            bool solvable = false;
            for (int jt = 0; jt < 600 && !solvable; jt += 2) {
                Game probe = g;
                for (int t = 0; t < 4000 && !probe.died && !probe.completed; ++t) {
                    stepTick(probe, (t >= jt && t < jt + 40) ? 1 : 0);
                }
                if (probe.completed && !probe.died) solvable = true;
            }
            SearchOptions opt;
            opt.tps = 4000.0;
            opt.beamWidth = 100;
            opt.quantY = 2.f;
            opt.quantV = 0.5f;
            opt.maxSteps = 500'000;
            opt.threads = 1;
            SearchResult const r = searchPath(g, opt);
            check(solvable && r.success, "tps_quant : 4000 TPS tight corridor solves with scaled retry quantization");
        }

        // 11. Direct touch-triggered persistent-item chain (1268 touch -> 1817 persistent -> 1811 gate, no 1812 trigger)
        {
            World w;
            w.levelName = "death_direct_persist_touch";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1);
            addInstantCount(w, uid++, -50.f, 1, 1, 10, false); // opens group 10 wall on attempt 2
            Obj sp = makeEffect(uid++, 1268, Modifier, 70.f, 165.f, 36.f, 36.f);
            sp.trigger = true;
            sp.touchTriggered = true;
            sp.tflags |= Obj::TF_ActivateGroup;
            w.trigMut(sp).targetGroup = 25;
            w.objs.push_back(sp);
            addPickup(w, uid++, 10.f, 1, 1, 25, true); // spawned by group 25, sets persistent item 1 = 1
            addBlockingWall(w, uid, 280.f, 10);
            finishWorld(w);

            DeathGimmickInfo const info = detectDeathGimmick(w);
            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.beamWidth = 120;
            opt.maxSteps = 500'000;
            opt.threads = 1;
            SearchResult const r = solveWithDeathGimmick(g, opt);
            bool replayOk = false;
            if (r.success && r.hasSetup) {
                Game rg;
                setupGame(rg, w);
                for (uint8_t b : r.setupInputs) {
                    stepTick(rg, b);
                    if (rg.died || rg.completed) break;
                }
                if (rg.died) {
                    CarryOverState const co = captureCarryOver(rg, true);
                    resetGameWithCarryOver(rg, co);
                    for (uint8_t b : r.inputs) {
                        stepTick(rg, b);
                        if (rg.died || rg.completed) break;
                    }
                    replayOk = (!rg.died && rg.completed);
                }
            }
            check(info.onDeathUids.empty() && !info.directPersistUids.empty() && info.hasDeathPersistentChain &&
                          r.success && r.hasSetup && r.attempts == 2 && replayOk,
                  "death_direct_persist : touch 1268 -> 1817 persistent chain solves two-phase without 1812");
        }

        // 12. Checkpoint 2.2 (2063) is treated as inert in classic mode and flagged only in platformer mode
        {
            World wClassic;
            wClassic.platformer = false;
            Obj cp = makeEffect(1, ObjId::Checkpoint, Modifier, 100.f, 105.f, 30.f, 30.f);
            cp.trigger = true;
            wClassic.objs.push_back(cp);
            World wPlat = wClassic;
            wPlat.platformer = true;
            check(unsupportedReason(wClassic, cp) == nullptr && unsupportedReason(wPlat, cp) != nullptr,
                  "checkpoint_2063 : inert in classic mode, reported in platformer mode");
        }

        // 13. Dead-end wall well beyond wideProbe (back <= 180) must backtrack past the split instead of exhausting
        {
            World w;
            w.levelName = "wideprobe_backtrack";
            w.length = 1100.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.startMode = 1;  // Ship
            w.hasTriggerData = true;
            int uid = 1;
            // Ship mode from start: staying in the low tunnel (y=90..180) flies smoothly for ~500 ticks then hits
            // a solid wall at x=900. The only exit is climbing above the divider (y=210..330) before x=240.
            for (float x = 240.f; x <= 900.f; x += 30.f)
                w.objs.push_back(makeBlock(uid++, x, 195.f, Solid, 30.f, 30.f));
            for (float y = 105.f; y <= 195.f; y += 30.f)
                w.objs.push_back(makeBlock(uid++, 900.f, y, Solid, 30.f, 30.f));
            // Upper tunnel ceiling well above the divider so the ship can fly over x=900 cleanly.
            for (float x = 240.f; x <= 900.f; x += 30.f)
                w.objs.push_back(makeBlock(uid++, x, 375.f, Solid, 30.f, 30.f));
            finishWorld(w);

            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.beamWidth = 200;
            opt.maxBeamWidth = 3200;
            opt.softInterval = 120;
            opt.maxSteps = 500'000;
            opt.threads = 1;
            SearchResult const r = searchPath(g, opt);
            check(r.success, "wideprobe_backtrack : backtracks past local wideProbe window to clear wall");
        }

        // 14. Post-death carry-over states violating settings-menu rules must be filtered out (no tick-0 kMenuKiller)
        {
            World w;
            w.levelName = "death_gimmick_menu_filter";
            w.length = 800.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            int uid = 1;
            addPersist(w, uid++, -100.f, 1);
            addInstantCount(w, uid++, -50.f, 1, 2, 10, false); // opens only if item 1 == 2 (forbidden by menu)
            // Touch-triggered 1268 -> 1817 sets persistent item 1 = 2 (forbidden menu value).
            Obj sp = makeEffect(uid++, 1268, Modifier, 70.f, 165.f, 36.f, 36.f);
            sp.trigger = true;
            sp.touchTriggered = true;
            sp.tflags |= Obj::TF_ActivateGroup;
            w.trigMut(sp).targetGroup = 25;
            w.objs.push_back(sp);
            addPickup(w, uid++, 10.f, 1, 2, 25, true);
            addBlockingWall(w, uid, 280.f, 10);
            finishWorld(w);
            World::MenuItem menu;
            menu.item = 1;
            menu.hasPrefer = true;
            menu.prefer = 1;
            menu.forbid.push_back(2);
            w.menus.push_back(menu);
            w.persistentItems.emplace_back(1, 1);

            DeathGimmickInfo const info = detectDeathGimmick(w);
            Game g;
            setupGame(g, w);
            SearchOptions opt;
            opt.beamWidth = 64;
            opt.maxSteps = 2'500'000;
            opt.threads = 1;
            std::vector<DeathSetupCandidate> const cands = findDeathSetupStates(g, info, opt, 4);
            check(cands.empty(), "death_gimmick_menu_filter : skips setup carry-over states that violate menu rules");
        }

        // 15. The collision scan may only skip triggers whose touch has no effect at all
        {
            World w;
            w.levelName = "collision_noop";
            w.length = 1200.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 105.f;
            w.enable22 = true;
            w.hasTriggerData = true;
            auto add = [&](int uid, int id, int type, float x, float y) -> Obj& {
                Obj o = makeEffect(uid, id, type, x, y, 30.f, 30.f);
                o.trigger = true;
                w.objs.push_back(o);
                return w.objs.back();
            };
            add(1, ObjId::PickupTrigger, Modifier, 50.f, 105.f);
            add(2, ObjId::PickupTrigger, EnterEffectObject, 100.f, 105.f);
            add(3, ObjId::ToggleTrigger, Modifier, 150.f, 105.f).touchTriggered = true;
            w.trigMut(w.objs.back()).targetGroup = 20;
            add(4, ObjId::StateBlock, Modifier, 200.f, 105.f);
            Obj& rotated = add(5, ObjId::PickupTrigger, Modifier, 250.f, 105.f);
            rotated.hasStartRS = true;
            rotated.startRotX = rotated.startRotY = 45.f;
            w.addGroup(add(6, ObjId::PickupTrigger, Modifier, 300.f, 105.f), 30);
            add(7, ObjId::MoveTrigger, Modifier, 10.f, 700.f);
            w.trigMut(w.objs.back()).targetGroup = 30;
            w.trigMut(w.objs.back()).mvY = 10.f;
            Obj switched = makeBlock(8, 600.f, 700.f);
            w.addGroup(switched, 20);
            w.objs.push_back(switched);
            finishWorld(w);

            auto skipped = [&](int uid) {
                return (w.hotObjs[static_cast<size_t>(w.indexOfUid(uid))].flags & HF_CollisionNoop) != 0;
            };
            bool const flagsOk = skipped(1) && skipped(2) && !skipped(3) && !skipped(4) && !skipped(5) && !skipped(6) &&
                                 skipped(7) && !skipped(8);
            Game g;
            setupGame(g, w);
            bool stateBlockSeen = false;
            bool obbSeen = false;
            for (int t = 0; t < 400 && !g.died && !g.completed; ++t) {
                stepTick(g, 0);
                stateBlockSeen = stateBlockSeen || !g.trig.stateBlk.empty();
                obbSeen = obbSeen || g.obbGap < 13.f;
            }
            bool const touched = g.objByUid(8).disabled();
            w.objs[static_cast<size_t>(w.indexOfUid(1))].touchTriggered = true;
            finishWorld(w);
            check(flagsOk && stateBlockSeen && obbSeen && touched && !skipped(1),
                  "collision_noop : touch, state block, rotated and movable triggers stay in the collision scan");
        }

        return check.failures;
    }

    // "apsim synthhuman": tests Stage C recovery-safe centering, human straight-fly tradeoff, and anti-secret-way
    int cmdSynthHuman() {
        Checks check;
        auto finishWorld = [](World& w) {
            w.build();
        };
        auto replayCheck = [](Game const& start, std::vector<uint8_t> const& inputs) {
            Game g = start;
            for (uint8_t b : inputs) {
                stepTick(g, b);
                if (g.died || g.completed) break;
            }
            return g;
        };

        // 1. human_recovery_center: ship corridor where exact-rejoin window is narrow (<=2 ticks)
        // while recovery-safe window is wider -> robustifyPlan(recoverySafe=true) centers edges and completes.
        {
            World w;
            w.levelName = "human_recovery_center";
            w.length = 1100.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 255.f;
            w.startMode = 1; // Ship
            int uid = 1;
            // Solid ceiling & floor with a narrow mid-gate opening the ship must fly through.
            for (float x = 0.f; x <= 1100.f; x += 30.f) {
                w.objs.push_back(makeBlock(uid++, x, 135.f, Solid, 30.f, 30.f));
                w.objs.push_back(makeBlock(uid++, x, 375.f, Solid, 30.f, 30.f));
            }
            // Gate at x=450 leaving y=[225, 345] open (wide enough for recovery-safe shifts).
            for (float y = 165.f; y < 225.f; y += 30.f) w.objs.push_back(makeBlock(uid++, 450.f, y, Hazard, 30.f, 30.f));
            for (float y = 345.f; y < 375.f; y += 30.f) w.objs.push_back(makeBlock(uid++, 450.f, y, Hazard, 30.f, 30.f));
            finishWorld(w);

            Game start;
            setupGame(start, w);
            // Build an edge-hugging valid ship plan by finding the earliest surviving press tick.
            int firstOk = -1;
            std::vector<uint8_t> edgePlan;
            for (int a = 5; a < 180 && firstOk < 0; ++a) {
                std::vector<uint8_t> cand(900, 0);
                for (int t = a; t < a + 35 && t < 900; ++t) cand[static_cast<size_t>(t)] = 1;
                // Add gentle hold later if needed to stay off the floor before completion.
                for (int t = 320; t < 350; ++t) cand[static_cast<size_t>(t)] = 1;
                for (int t = 550; t < 580; ++t) cand[static_cast<size_t>(t)] = 1;
                Game g = replayCheck(start, cand);
                if (!g.died && g.completed) {
                    firstOk = a;
                    cand.resize(static_cast<size_t>(g.tick));
                    edgePlan = std::move(cand);
                }
            }
            if (firstOk < 0) {
                // Fallback: search a valid plan and measure it.
                SearchOptions so;
                so.beamWidth = 100;
                so.maxSteps = 5'000'000;
                so.threads = 1;
                SearchResult sr = searchPath(start, so);
                edgePlan = sr.inputs;
            }
            // Verify baseline exact-rejoin cannot center a ship press (narrow/noConverge), while recoverySafe does!
            RobustOptions exactOpt;
            exactOpt.apply = true;
            exactOpt.maxShift = 8;
            exactOpt.settle = 90;
            exactOpt.minPressGap = 4;
            exactOpt.recoverySafe = false;
            RobustReport exactRep;
            (void)robustifyPlan(start, edgePlan, exactOpt, &exactRep);

            RobustOptions recOpt = exactOpt;
            recOpt.recoverySafe = true;
            recOpt.recoveryHorizon = 96;
            recOpt.recoveryBeam = 20;
            recOpt.tps = w.tps;
            RobustReport recRep;
            std::vector<uint8_t> recOut = robustifyPlan(start, edgePlan, recOpt, &recRep);
            Game rg = replayCheck(start, recOut);
            std::printf("  human_recovery_center : exact(moved=%d avg=%.2f noConv=%d) rec(moved=%d used=%d centered=%d avg=%.2f valid=%d dead=%d complete=%d)\n",
                        exactRep.moved, exactRep.avgWindow, exactRep.noConverge,
                        recRep.moved, recRep.recoveryUsed, recRep.recoveryCentered, recRep.avgWindow,
                        recRep.validated ? 1 : 0, rg.died ? 1 : 0, rg.completed ? 1 : 0);
            check(!edgePlan.empty() && exactRep.avgWindow <= 2.0 && recRep.recoveryUsed > 0 &&
                      recRep.avgWindow > 2.0 && recRep.validated && !rg.died && rg.completed,
                  "human_recovery_center : centers narrow flying press in recovery-safe window and replays dead=0 complete=1");

            // A later gate in the way of some centered plans: their tail checks fail after the walk went on.
            World wl = w;
            wl.length = 2300.f;
            wl.objs.clear();
            uid = 1;
            for (float x = 0.f; x <= 2300.f; x += 30.f) {
                wl.objs.push_back(makeBlock(uid++, x, 135.f, Solid, 30.f, 30.f));
                wl.objs.push_back(makeBlock(uid++, x, 375.f, Solid, 30.f, 30.f));
            }
            for (float x : {450.f, 900.f, 1350.f, 1800.f}) {
                bool const low = x == 900.f || x == 1800.f;
                for (float y = 165.f; y < (low ? 195.f : 255.f); y += 30.f) wl.objs.push_back(makeBlock(uid++, x, y, Hazard, 30.f, 30.f));
                for (float y = low ? 285.f : 345.f; y < 375.f; y += 30.f) wl.objs.push_back(makeBlock(uid++, x, y, Hazard, 30.f, 30.f));
            }
            finishWorld(wl);
            Game longStart;
            setupGame(longStart, wl);
            SearchOptions so;
            so.beamWidth = 100;
            so.maxSteps = 5'000'000;
            so.maxTicks = 400000;
            so.threads = 1;
            SearchResult const sr = searchPath(longStart, so);
            RobustReport oneRep;
            std::vector<uint8_t> const oneOut = robustifyPlan(longStart, sr.inputs, recOpt, &oneRep);
            bool same = sr.success && oneRep.recoveryCentered > 0;
            for (int threads : {2, 4, 12}) {
                RobustOptions many = recOpt;
                many.threads = threads;
                RobustReport manyRep;
                std::vector<uint8_t> const manyOut = robustifyPlan(longStart, sr.inputs, many, &manyRep);
                same = same && manyOut == oneOut && manyRep.windows == oneRep.windows && manyRep.moved == oneRep.moved &&
                       manyRep.recoveryUsed == oneRep.recoveryUsed && manyRep.narrowRelease == oneRep.narrowRelease;
            }
            check(same, "robust_threads : same plan and report at 1, 2, 4 and 12 threads");

            std::atomic<bool> cancelled{true};
            RobustOptions stopOpt = recOpt;
            stopOpt.threads = 4;
            RobustReport stopRep;
            check(robustifyPlan(longStart, sr.inputs, stopOpt, &stopRep, &cancelled) == sr.inputs && stopRep.moved == 0,
                  "robust_threads : a cancelled run gives the plan back unchanged");
        }

        // 2. human_straight_fly: tight spiked ship corridor where beam search minimizing presses grazes
        // with fewer clicks while humanClicks=true chooses a smoother, higher-clearance centered path without jitter spam.
        {
            World w;
            w.levelName = "human_straight_fly";
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 270.f;
            w.startMode = 1; // Ship
            int uid = 1;
            // Solid floor top=210 (center 195), ceiling bot=330 (center 345) -> tunnel [210, 330], center 270.
            // Dense floor/ceiling spikes leave a 62px gap [239, 301] (player=30px -> max center clearance 16px).
            for (float x = 0.f; x <= 3000.f; x += 30.f) {
                w.objs.push_back(makeBlock(uid++, x, 195.f, Solid, 30.f, 30.f));
                w.objs.push_back(makeBlock(uid++, x, 345.f, Solid, 30.f, 30.f));
            }
            for (float x = 300.f; x <= 1750.f; x += 60.f) {
                w.objs.push_back(makeBlock(uid++, x, 224.f, Hazard, 24.f, 30.f));
                w.objs.push_back(makeBlock(uid++, x, 316.f, Hazard, 24.f, 30.f));
            }
            finishWorld(w);

            auto measureFly = [](Game const& start, std::vector<uint8_t> const& inputs) {
                struct M {
                    int presses = 0;
                    int minGap = 1 << 30;
                    double avgHazGap = 0.0;
                    double avgCenterOff = 0.0;
                    bool dead = false;
                    bool completed = false;
                } m;
                Game g = start;
                uint8_t prev = 0;
                int lastP = -1000000;
                double gapSum = 0.0;
                double offSum = 0.0;
                int n = 0;
                for (size_t t = 0; t < inputs.size(); ++t) {
                    uint8_t const b = inputs[t];
                    if ((b & 1) && !(prev & 1)) {
                        ++m.presses;
                        if (lastP > -100000) m.minGap = std::min(m.minGap, static_cast<int>(t) - lastP);
                        lastP = static_cast<int>(t);
                    }
                    prev = b;
                    stepTick(g, b);
                    if (g.p1.x >= 300.f && g.p1.x <= 1750.f) {
                        // Exact vertical clearance to spike corridor [239, 301] (player half-height 15).
                        float const clear = std::max(0.f, std::min(g.p1.y - 15.f - 239.f, 301.f - (g.p1.y + 15.f)));
                        gapSum += clear;
                        offSum += std::fabs(g.p1.y - 270.f);
                        ++n;
                    }
                    if (g.died || g.completed) break;
                }
                m.avgHazGap = n ? gapSum / n : 0.0;
                m.avgCenterOff = n ? offSum / n : 0.0;
                m.dead = g.died;
                m.completed = g.completed;
                return m;
            };

            Game start;
            setupGame(start, w);

            SearchOptions baseOpt;
            baseOpt.beamWidth = 150;
            baseOpt.maxBeamWidth = 1600;
            baseOpt.maxSteps = 5'000'000;
            baseOpt.threads = 1;
            baseOpt.humanClicks = false;
            SearchResult baseR = searchPath(start, baseOpt);
            auto bm = measureFly(start, baseR.inputs);

            SearchOptions humOpt = baseOpt;
            humOpt.humanClicks = true;
            SearchResult humR = searchPath(start, humOpt);
            auto hm = measureFly(start, humR.inputs);

            std::printf("  human_straight_fly : base(presses=%d minGap=%d avgClr=%.2f avgOff=%.2f dead=%d done=%d) human(presses=%d minGap=%d avgClr=%.2f avgOff=%.2f dead=%d done=%d)\n",
                        bm.presses, bm.presses > 1 ? bm.minGap : 0, bm.avgHazGap, bm.avgCenterOff, bm.dead ? 1 : 0, bm.completed ? 1 : 0,
                        hm.presses, hm.presses > 1 ? hm.minGap : 0, hm.avgHazGap, hm.avgCenterOff, hm.dead ? 1 : 0, hm.completed ? 1 : 0);
            check(baseR.success && humR.success && !hm.dead && hm.completed &&
                      hm.avgHazGap > bm.avgHazGap && hm.avgCenterOff < bm.avgCenterOff &&
                      hm.presses >= 18 && hm.presses < bm.presses &&
                      (hm.presses <= 1 || hm.minGap >= 10),
                  "human_straight_fly : chooses smoother higher-clearance path without jitter spam");
        }

        // 3. anti_secret_way: (a) intended lower portal corridor + easier open roof above;
        // (b) blocked intended corridor still completes via deep backoff (rung >= 3).
        {
            auto makeSecretWorld = [](bool blockCorridor) {
                World w;
                w.levelName = blockCorridor ? "anti_secret_blocked" : "anti_secret_open";
                w.length = 2200.f;
                w.maxGameplayY = 2400.f;
                w.startX = 0.f;
                w.startY = 200.f;
                w.startMode = 1; // Ship
                int uid = 1;
                // Single-layer ceiling divider at y=330 (rect [315, 345]) above built-in ground y=90..105.
                // Ship flying above y=345 is >160px above the lower portal [105, 165], so portalReach(160) does
                // not catch it and escaped() sees only 1 layer.
                for (float x = 300.f; x <= 1150.f; x += 30.f) {
                    w.objs.push_back(makeBlock(uid++, x, 330.f, Solid, 30.f, 30.f));
                }
                // Tall entrance barrier forcing extra maneuvering inside the lower corridor (open roof is easier!).
                for (float x = 580.f; x <= 980.f; x += 90.f) {
                    w.objs.push_back(makeBlock(uid++, x, 130.f, Hazard, 24.f, 50.f));
                    w.objs.push_back(makeBlock(uid++, x + 45.f, 290.f, Hazard, 24.f, 50.f));
                }
                // Intended corridor guide: Gravity-flip + SpeedFast? Use InverseGravityPortal + NormalGravityPortal
                // (mode/gravity portals are >160px below roof y>=360, so open_off bypasses them cleanly while
                // antiSecretWay catches both envelope escape and separated portal bypass).
                Obj p1 = makeBlock(uid++, 480.f, 135.f, InverseGravityPortal, 36.f, 60.f);
                p1.id = 11;
                w.objs.push_back(p1);
                // Solid collar above p1 inside the corridor so taking the corridor goes through p1.
                for (float y = 180.f; y <= 300.f; y += 30.f)
                    w.objs.push_back(makeBlock(uid++, 480.f, y, Solid, 30.f, 30.f));
                Obj p2 = makeBlock(uid++, 1050.f, 270.f, NormalGravityPortal, 36.f, 60.f);
                p2.id = 10;
                w.objs.push_back(p2);
                if (blockCorridor) {
                    for (float y = 120.f; y < 315.f; y += 30.f)
                        w.objs.push_back(makeBlock(uid++, 800.f, y, Solid, 30.f, 30.f));
                }
                w.build();
                return w;
            };

            auto tookRoof = [](Game const& start, std::vector<uint8_t> const& inputs) {
                Game g = start;
                float maxY = 0.f;
                for (uint8_t b : inputs) {
                    stepTick(g, b);
                    if (g.p1.x >= 400.f && g.p1.x <= 1050.f) maxY = std::max(maxY, g.p1.y);
                    if (g.died || g.completed) break;
                }
                return maxY;
            };
            auto hitGravityPortal = [](Game const& start, std::vector<uint8_t> const& inputs) {
                Game g = start;
                bool hit = false;
                for (uint8_t b : inputs) {
                    stepTick(g, b);
                    if (g.p1.isUpsideDown) hit = true;
                    if (g.died || g.completed) break;
                }
                return hit;
            };

            World wOpen = makeSecretWorld(false);
            Game gOpen;
            setupGame(gOpen, wOpen);
            SearchOptions optOff;
            optOff.beamWidth = 120;
            optOff.maxBeamWidth = 1600;
            optOff.maxSteps = 5'000'000;
            optOff.threads = 1;
            optOff.antiSecretWay = false;
            SearchResult rOff = searchPath(gOpen, optOff);
            float const maxYOff = tookRoof(gOpen, rOff.inputs);
            bool const portalOff = hitGravityPortal(gOpen, rOff.inputs);

            SearchOptions optOn = optOff;
            optOn.antiSecretWay = true;
            SearchResult rOn = searchPath(gOpen, optOn);
            float const maxYOn = tookRoof(gOpen, rOn.inputs);
            bool const portalOn = hitGravityPortal(gOpen, rOn.inputs);
            Game repOn = replayCheck(gOpen, rOn.inputs);

            World wBlocked = makeSecretWorld(true);
            Game gBlocked;
            setupGame(gBlocked, wBlocked);
            SearchOptions optBlk = optOn;
            optBlk.beamWidth = 120;
            optBlk.maxBeamWidth = 2400;
            SearchResult rBlk = searchPath(gBlocked, optBlk);
            Game repBlk = replayCheck(gBlocked, rBlk.inputs);

            std::printf("  anti_secret_way : open_off(ok=%d maxY=%.1f portal=%d) open_on(ok=%d maxY=%.1f portal=%d) blocked_on(ok=%d dead=%d done=%d wid=%d)\n",
                        rOff.success ? 1 : 0, maxYOff, portalOff ? 1 : 0,
                        rOn.success ? 1 : 0, maxYOn, portalOn ? 1 : 0,
                        rBlk.success ? 1 : 0, repBlk.died ? 1 : 0, repBlk.completed ? 1 : 0, rBlk.stats.widenings);
            check(rOn.success && !repOn.died && repOn.completed && portalOn && maxYOn < 330.f &&
                      rOff.success && maxYOff > 340.f && !portalOff,
                  "anti_secret_way : stays inside intended lower portal corridor instead of open roof");
            check(rBlk.success && !repBlk.died && repBlk.completed,
                  "anti_secret_way : blocked intended corridor still completes via deep backoff");

            // find secret ways: leaves the corridor by itself, also with the other option left on, and says so
            // find secret ways: a route through the corridor, and the detour over the roof past both portals proved
            std::vector<SecretWay> const found = searchSecretWays(gOpen, rOn.inputs, optOn);
            check(rOn.success && !found.empty() && std::all_of(found.begin(), found.end(), [&](SecretWay const& way) {
                      Game const rep = replayCheck(gOpen, way.inputs);
                      return !way.inputs.empty() && !rep.died && way.to > way.from && ticksWithinRules(way.inputs, swiftRulesOf(optOn, wOpen.tps), 0, true) == way.inputs.size();
                  }), "secret_ways : detours from a normal route are found and replay alive");

            // a ship flying over a level that is closed at the top, and one that leaves out a mode portal
            auto waysOf = [&](bool roof, float portalY) {
                World w;
                w.levelName = "secret_ways";
                w.length = 3000.f;
                w.maxGameplayY = 2400.f;
                w.startY = 400.f;
                w.startMode = 1;
                int uid = 1;
                for (float x = 300.f; x <= 2400.f; x += 30.f) {
                    w.objs.push_back(makeBlock(uid++, x, 30.f, Solid, 30.f, 30.f));
                    if (roof) w.objs.push_back(makeBlock(uid++, x, 240.f, Solid, 30.f, 30.f));
                }
                for (float x = 450.f; x <= 2400.f; x += 300.f) w.objs.push_back(makeBlock(uid++, x, 120.f, YellowJumpRing, 30.f, 30.f));
                if (portalY > 0.f) {
                    Obj portal = makeBlock(uid++, 1500.f, portalY, BallPortal, 36.f, 60.f);
                    portal.id = 47;
                    w.objs.push_back(portal);
                }
                w.build();
                Game g;
                setupGame(g, w);
                std::vector<uint8_t> fly;  // keeps its height
                for (Game at = g; fly.size() < 1200 && !at.died && !at.completed; stepTick(at, fly.back())) fly.push_back(at.p1.y < 400.f);
                return findSecretWays(g, fly);
            };
            auto const over = waysOf(true, 0.f);
            auto const past = waysOf(false, 520.f);
            check(over.size() == 1 && over[0].outside && over[0].portals == 0 && over[0].to > over[0].from, "secret_ways : flying over the level is found");
            check(past.size() == 1 && !past[0].outside && past[0].portals == 1, "secret_ways : a portal flown past is found");
            check(waysOf(false, 0.f).empty(), "secret_ways : a level without a roof has none");

            {
                // over the level to its end: the ghost goes a while after it is clearly outside, and the second player is not there
                World w;
                w.levelName = "secret_ghost";
                w.length = 3000.f;
                w.maxGameplayY = 2400.f;
                w.startY = 400.f;
                w.startMode = 1;
                int uid = 1;
                for (float x = 300.f; x <= 2400.f; x += 30.f)
                    for (float y : {30.f, 240.f}) w.objs.push_back(makeBlock(uid++, x, y, Solid, 30.f, 30.f));
                for (float x = 450.f; x <= 2400.f; x += 300.f) w.objs.push_back(makeBlock(uid++, x, 120.f, YellowJumpRing, 30.f, 30.f));
                w.build();
                Game g;
                setupGame(g, w);
                auto hover = [&](float height) {
                    std::vector<uint8_t> fly;
                    for (Game at = g; fly.size() < 4000 && !at.died && !at.completed; stepTick(at, fly.back())) fly.push_back(at.p1.y < height);
                    return fly;
                };
                SecretWay way;
                way.inputs = hover(400.f);
                way.to = 100.0;
                way.outside = true;
                way.toTick = static_cast<int>(way.inputs.size());
                way.fromTick = 960;
                auto const ghosts = secretGhosts(g, hover(350.f), {way, SecretWay{}});
                double const seconds = ghosts.size() == 1 ? static_cast<double>(ghosts[0].poses.size()) / w.tps : 0.0;
                check(ghosts.size() == 1 && ghosts[0].escapes && ghosts[0].fromTick == 240 && seconds >= 4.0 && ghosts[0].fromTick + ghosts[0].poses.size() < way.inputs.size() && !ghosts[0].poses[0][1].there &&
                              ghosts[0].poses.back()[0].y > 330.f,
                      "secret_ways : the ghost of a way over the level ends once it is clearly outside");
                // one in the first 3 seconds, and one that starts with the level and shares no click with the route
                bool early = true;
                for (int from : {0, 100}) {
                    way.fromTick = from;
                    std::vector<uint8_t> route = hover(350.f);
                    if (from == 0) route[0] = way.inputs[0] ^ 1;
                    auto const at = secretGhosts(g, route, {way});
                    Game first = g;
                    stepTick(first, way.inputs[0]);
                    early = early && at.size() == 1 && at[0].fromTick == 0 && at[0].escapes && at[0].poses[0][0].x == first.p1.x && at[0].poses[0][0].y == first.p1.y;
                }
                check(early, "secret_ways : a way in the first seconds has its ghost from the first tick on");
            }

            // a ship in a closed corridor with a portal that fills it: no way around, unless the roof has a hole before it
            auto corridor = [&](bool hole, int threads) {
                World w;
                w.levelName = "secret_corridor";
                w.length = 3000.f;
                w.maxGameplayY = 2400.f;
                w.startY = 130.f;
                w.startMode = 1;
                int uid = 1;
                for (float x = -60.f; x <= 2700.f; x += 30.f) {
                    w.objs.push_back(makeBlock(uid++, x, 30.f, Solid, 30.f, 30.f));
                    if (!hole || x < 600.f || x > 1000.f) w.objs.push_back(makeBlock(uid++, x, 255.f, Solid, 30.f, 30.f));
                }
                Obj portal = makeBlock(uid++, 1500.f, 145.f, UfoPortal, 36.f, 190.f);
                portal.id = 111;
                w.objs.push_back(portal);
                w.build();
                Game g;
                setupGame(g, w);
                SearchOptions o;
                o.threads = threads;
                SearchResult const r = searchPath(g, o);
                if (!r.success) return std::string("no route");
                std::string text;
                auto const ways = searchSecretWays(g, r.inputs, o);
                auto const ghosts = secretGhosts(g, r.inputs, ways);
                if (ghosts.size() != ways.size()) text += "not one ghost for each; ";
                for (SecretGhost const& ghost : ghosts) {
                    // starts next to the route, goes elsewhere and ends next to it
                    Game rep = g;
                    float last = 1e9f;
                    float most = 0.f;
                    float first = -1.f;
                    std::vector<std::pair<float, float>> line;
                    for (uint8_t b : r.inputs) {
                        stepTick(rep, b);
                        line.emplace_back(rep.p1.x, rep.p1.y);
                    }
                    for (auto const& pose : ghost.poses) {
                        last = 1e9f;
                        for (auto const& [x, y] : line) last = std::min(last, std::fabs(x - pose[0].x) + std::fabs(y - pose[0].y));
                        most = std::max(most, last);
                        if (first < 0.f) first = last;
                    }
                    if (ghost.escapes || first > 20.f || most < 60.f || last > 50.f) text += "ghost is not a detour; ";
                }
                for (SecretWay const& way : ways) {
                    Game rep = g;
                    for (uint8_t b : way.inputs) stepTick(rep, b);
                    text += secretWayText(way) + (rep.died || way.inputs.empty() ? " not proved" : "") + "; ";
                }
                return text;
            };
            std::string const closed = corridor(false, 1);
            std::string const open = corridor(true, 1);
            check(closed.empty(), ("secret_ways : nothing found in a closed corridor " + closed).c_str());
            check(open.find("1 portal skipped") != std::string::npos && open.find("not proved") == std::string::npos,
                  ("secret_ways : the detour through a hole in the roof is found and proved: " + open).c_str());
            check(corridor(true, 3) == open, "secret_ways : the same ways with more threads");

            // the hard rule: a mode portal in the open may not be flown past, one behind a wall may
            auto keeps = [&](bool wall, float portalY, bool teleport = false) {
                World w;
                w.levelName = "anti_secret_portal";
                w.length = 1500.f;
                w.maxGameplayY = 2400.f;
                w.startY = 200.f;
                w.startMode = 1;
                int uid = 1;
                Obj portal = makeBlock(uid++, 600.f, portalY, BallPortal, 36.f, 60.f);
                portal.id = 47;
                w.objs.push_back(portal);
                if (teleport) w.objs.push_back(makeBlock(uid++, 570.f, portalY, TeleportPortal, 25.f, 90.f));
                for (float x = 300.f; x <= 900.f; x += 30.f) {
                    w.objs.push_back(makeBlock(uid++, x, 30.f, Solid, 30.f, 30.f));
                    if (wall) w.objs.push_back(makeBlock(uid++, x, 300.f, Solid, 30.f, 30.f));
                }
                w.build();
                Game g;
                setupGame(g, w);
                std::vector<uint8_t> const none(900, 0);
                return search_impl::ticksWithPortals(g, none) == none.size();
            };
            check(!keeps(false, 360.f) && keeps(true, 360.f) && keeps(false, 120.f) && keeps(false, 360.f, true),
                  "anti_secret_way : a mode portal of the way has to be taken, one behind a wall or a teleport not");

            // two players at 3x speed, as mini ships with normal gravity, just past a portal above them
            auto leftOut = [&](int type, int id, bool tookMini = false, bool secondWave = false, float y = 200.f) {
                World w;
                w.levelName = "anti_secret_state";
                w.length = 1500.f;
                w.startY = 200.f;
                w.startMode = 1;
                w.twoPlayer = true;
                Obj portal = makeBlock(1, 600.f, 300.f, type, 36.f, 60.f);
                portal.id = id;
                w.objs.push_back(portal);
                if (tookMini) w.objs.push_back(makeBlock(2, 600.f, 200.f, MiniSizePortal, 36.f, 60.f));
                w.build();
                Game g;
                setupGame(g, w);
                for (size_t i = 0; i < w.objs.size(); ++i)
                    if (tookMini && w.objs[i].type == MiniSizePortal) g.osMut(static_cast<int>(i)).activatedByPlayer1 = g.osMut(static_cast<int>(i)).activatedByPlayer2 = true;
                g.isDualMode = g.twoPlayerMode = true;
                g.p1.x = 640.f;
                g.p1.y = 200.f;
                g.p1.vehicleSize = 0.6f;
                g.p1.playerSpeed = 1.3f;
                g.p1.y = y;
                g.p2 = g.p1;
                if (secondWave) {
                    g.p2.isShip = false;
                    g.p2.isDart = true;
                }
                g.tick = 8;
                search_impl::PortalRule rule;
                rule.build(w);
                search_impl::PortalRule::Near before;
                float const left = g.p1.x - playerRect(g.p1).x;
                g.p1.x = g.p2.x = 616.f + left;  // the portal ends at 618
                rule.look(g, before);
                g.p1.x = g.p2.x = 620.f + left;
                return rule.missed(g, before) >= 0;
            };
            check(!leftOut(Modifier, ObjId::SpeedFaster) && !leftOut(MiniSizePortal, 101) && !leftOut(ShipPortal, 13) && !leftOut(NormalGravityPortal, 10),
                  "anti_secret_way : a portal that sets the state the player already has is ignored");
            check(leftOut(Modifier, ObjId::SpeedFast) && leftOut(RegularSizePortal, 99) && leftOut(WavePortal, 660) && leftOut(InverseGravityPortal, 11) && leftOut(GravityTogglePortal, 2926),
                  "anti_secret_way : a speed, size, mode or gravity portal that changes something has to be taken");
            check(leftOut(ShipPortal, 13, false, true), "anti_secret_way : a portal counts when it changes only one of two players next to each other");
            check(leftOut(WavePortal, 660, false, false, 300.f), "anti_secret_way : a portal slipped past at its own height is missed");
            check(leftOut(WavePortal, 660, true), "anti_secret_way : a size portal does not stand in for the mode portal next to it");

            // both took a portal, the one behind it changes nothing, and they fly below the block under that one
            auto wentAround = [&](bool took, bool block, bool otherInside = false) {
                World w;
                w.levelName = "anti_secret_around";
                w.length = 1500.f;
                w.startY = 200.f;
                w.startMode = 1;
                w.twoPlayer = true;
                Obj portal = makeBlock(1, 540.f, 300.f, ShipPortal, 36.f, 60.f);
                portal.id = 13;
                w.objs.push_back(portal);
                portal = makeBlock(2, 600.f, 300.f, NormalGravityPortal, 36.f, 20.f);
                portal.id = 10;
                w.objs.push_back(portal);
                if (block) w.objs.push_back(makeBlock(3, 600.f, 255.f, Solid, 60.f, 30.f));
                w.build();
                Game g;
                setupGame(g, w);
                for (size_t i = 0; i < w.objs.size(); ++i)
                    if (took && w.objs[i].type == ShipPortal) g.osMut(static_cast<int>(i)).activatedByPlayer1 = g.osMut(static_cast<int>(i)).activatedByPlayer2 = true;
                g.isDualMode = g.twoPlayerMode = true;
                g.p1.y = 200.f;
                g.p2 = g.p1;
                if (otherInside) g.p2.y = 325.f;
                g.tick = 8;
                search_impl::PortalRule rule;
                rule.build(w);
                search_impl::PortalRule::Near before;
                float const left = g.p1.x - playerRect(g.p1).x;
                g.p1.x = g.p2.x = 616.f + left;  // the portal ends at 618
                rule.look(g, before);
                g.p1.x = g.p2.x = 620.f + left;
                return rule.missed(g, before) >= 0 && rule.missedBy(g, before, 1, 200.f) >= 0;
            };
            check(wentAround(true, true), "anti_secret_way : a portal is missed by leaving its corridor, even one that changes nothing");
            check(!wentAround(true, false) && !wentAround(false, true), "anti_secret_way : without a wall, or on another way from the start, one that changes nothing is ignored");
            check(!wentAround(true, true, true), "anti_secret_way : a corridor the other player is in belongs to that one");

            // Player 1 took a wave portal at y 300 that leads into the lane below a platform, the players are at y1 and y2.
            // `plug`: spikes fill that lane somewhere. `row`: the lane is above a row of spikes instead, under a ceiling.
            // `stack`: a stack of spikes in the lane before its platform begins, only the way to that one is looked at.
            auto laneLeft = [&](bool took, float y1, float y2, bool plug, bool row = false, bool stack = false) {
                World w;
                w.levelName = "anti_secret_lane";
                w.length = 1500.f;
                w.startY = 300.f;
                w.startMode = 4;
                w.twoPlayer = true;
                Obj portal = makeBlock(1, 540.f, 300.f, WavePortal, 36.f, 60.f);
                portal.id = 660;
                w.objs.push_back(portal);
                if (row) {
                    w.objs.push_back(makeBlock(2, 660.f, 360.f, Solid, 300.f, 30.f));
                    for (int k = 0; k < 10; ++k) w.objs.push_back(makeBlock(10 + k, 585.f + 15.f * static_cast<float>(k), 260.f, Hazard, 6.f, 8.f));
                } else {
                    w.objs.push_back(makeBlock(2, 600.f, 270.f, Solid, 300.f, 30.f));
                    w.objs.push_back(makeBlock(3, 660.f, 360.f, Solid, 90.f, 15.f));
                }
                w.objs.push_back(makeBlock(4, 660.f, 300.f, Hazard, 6.f, plug ? 130.f : 50.f));
                for (int k = 0; stack && k < 4; ++k) w.objs.push_back(makeBlock(30 + k, 600.f, 310.f + 8.f * static_cast<float>(k), Hazard, 4.f, 8.f));
                w.build();
                Game g;
                setupGame(g, w);
                for (size_t i = 0; i < w.objs.size(); ++i)
                    if (took && w.objs[i].type == WavePortal) g.osMut(static_cast<int>(i)).activatedByPlayer1 = true;
                g.isDualMode = g.twoPlayerMode = true;
                g.p2 = g.p1;
                g.p1.y = y1;
                g.p2.y = y2;
                g.tick = 8;
                search_impl::PortalRule rule;
                rule.build(w);
                float const left = g.p1.x - playerRect(g.p1).x;
                bool found = false;
                bool alone = false;
                for (float x = 560.f; x < (stack ? 604.f : 640.f); x += 2.f) {
                    search_impl::PortalRule::Near before;
                    g.p1.x = g.p2.x = x + left;
                    rule.look(g, before);
                    g.p1.x = g.p2.x = x + 2.f + left;
                    found = found || rule.missed(g, before) >= 0;
                    alone = alone || rule.missedBy(g, before, 1, y2) >= 0;
                }
                return found && alone;
            };
            check(laneLeft(true, 420.f, 450.f, false), "anti_secret_way : a wave that leaves the lane its portal leads into for the one of the other player is refused");
            check(!laneLeft(false, 420.f, 450.f, false) && !laneLeft(true, 320.f, 450.f, false) && !laneLeft(true, 420.f, 320.f, false), "anti_secret_way : a lane somebody is in, or nobody was led into, is fine");
            check(!laneLeft(true, 420.f, 450.f, true), "anti_secret_way : a lane closed by spikes is no lane");

            check(laneLeft(true, 180.f, 150.f, false, true) && !laneLeft(true, 245.f, 150.f, false, true) && !laneLeft(true, 180.f, 300.f, false, true),
                  "anti_secret_way : a row of spikes bounds a lane as well, a tip between two of them has not left it");

            check(laneLeft(true, 375.f, 450.f, false, false, true) && !laneLeft(true, 300.f, 450.f, false, false, true),
                  "anti_secret_way : spikes before the platform are the start of the lane");

            // A saw or a platform in the middle of a corridor with an orb above and below it, the players pass at y1 and y2.
            auto sharesLane = [&](bool saw, float y1, float y2, bool sameMode, bool below = true) {
                World w;
                w.levelName = "anti_secret_modes";
                w.length = 1500.f;
                w.startY = 300.f;
                w.startMode = 1;
                w.twoPlayer = true;
                Obj portal = makeBlock(1, 900.f, 300.f, ShipPortal, 36.f, 60.f);
                portal.id = 13;
                w.objs.push_back(portal);
                w.objs.push_back(makeBlock(2, 600.f, 300.f, saw ? Hazard : Solid, saw ? 30.f : 90.f, saw ? 30.f : 15.f));
                if (saw) w.objs.back().radius = 15.f;
                for (float y : {360.f, 240.f}) {
                    if (y < 300.f && !below) continue;
                    w.objs.push_back(makeBlock(static_cast<int>(y), 610.f, y, YellowJumpRing, 30.f, 30.f));
                    w.objs.back().id = 36;
                }
                w.build();
                Game g;
                setupGame(g, w);
                g.isDualMode = g.twoPlayerMode = true;
                g.p2 = g.p1;
                if (!sameMode) {
                    g.p2.isShip = false;
                    g.p2.isSwing = true;
                }
                g.p1.y = y1;
                g.p2.y = y2;
                g.tick = 8;
                search_impl::PortalRule rule;
                rule.build(w);
                float const left = g.p1.x - playerRect(g.p1).x;
                for (float x = 540.f; x < 660.f; x += 2.f) {
                    search_impl::PortalRule::Near before;
                    g.p1.x = g.p2.x = x + left;
                    rule.look(g, before);
                    g.p1.x = g.p2.x = x + 2.f + left;
                    if (rule.missed(g, before) >= 0) return true;
                }
                return false;
            };
            check(sharesLane(true, 360.f, 350.f, false) && sharesLane(false, 240.f, 250.f, false), "anti_secret_way : two players of different modes don't share one of two lanes");
            check(!sharesLane(true, 360.f, 240.f, false) && !sharesLane(false, 360.f, 240.f, false) && !sharesLane(true, 360.f, 350.f, true) && !sharesLane(true, 360.f, 350.f, false, false),
                  "anti_secret_way : a lane each, the same mode, or one lane only is fine");

            // A tunnel with a spike in it from x 570 to 660 leads to a ship portal at 690 (y 300), or `split`: a platform from
            // 570 to 660 at y 300, a stack of spikes behind it and an orb above and below. The players pass at y1 and y2.
            auto passes = [&](bool split, float y1, float y2, bool second = true) {
                World w;
                w.levelName = "anti_secret_tunnel";
                w.length = 1500.f;
                w.startY = 300.f;
                w.startMode = 1;
                w.twoPlayer = true;
                Obj portal = makeBlock(1, split ? 780.f : 690.f, 300.f, ShipPortal, 36.f, 60.f);
                portal.id = 13;
                w.objs.push_back(portal);
                if (split) {
                    w.objs.push_back(makeBlock(2, 615.f, 300.f, Solid, 90.f, 15.f));
                    w.objs.push_back(makeBlock(3, 650.f, 430.f, Solid, 300.f, 30.f));
                    w.objs.push_back(makeBlock(4, 650.f, 170.f, Solid, 300.f, 30.f));
                    for (int k = 0; k < (second ? 4 : 1); ++k) w.objs.push_back(makeBlock(10 + k, 690.f, 288.f + 8.f * static_cast<float>(k), Hazard, 4.f, 8.f));
                    for (float y : {360.f, 240.f}) {
                        w.objs.push_back(makeBlock(20 + static_cast<int>(y), 640.f, y, YellowJumpRing, 30.f, 30.f));
                        w.objs.back().id = 36;
                    }
                } else {
                    w.objs.push_back(makeBlock(2, 615.f, 265.f, Solid, 90.f, 20.f));
                    w.objs.push_back(makeBlock(3, 615.f, 335.f, Solid, 90.f, 20.f));
                    if (second) w.objs.push_back(makeBlock(4, 615.f, 280.f, Hazard, 6.f, 10.f));
                }
                w.build();
                Game g;
                setupGame(g, w);
                g.isDualMode = g.twoPlayerMode = true;
                g.p2 = g.p1;
                g.p1.y = y1;
                g.p2.y = y2;
                g.tick = 8;
                search_impl::PortalRule rule;
                rule.build(w);
                float const left = g.p1.x - playerRect(g.p1).x;
                for (float x = 560.f; x < 705.f; x += 2.f) {
                    search_impl::PortalRule::Near before;
                    g.p1.x = g.p2.x = x + left;
                    rule.look(g, before);
                    g.p1.x = g.p2.x = x + 2.f + left;
                    if (rule.missed(g, before) >= 0) return false;
                }
                return true;
            };
            check(!passes(false, 365.f, 450.f) && passes(false, 300.f, 450.f) && passes(false, 365.f, 300.f), "anti_secret_way : somebody goes through the tunnel that leads to a portal");
            check(passes(false, 365.f, 450.f, false), "anti_secret_way : blocks without spikes between them are no tunnel");
            check(!passes(true, 360.f, 380.f) && passes(true, 360.f, 240.f), "anti_secret_way : a platform that goes on as spikes has a player on each side");
            check(passes(true, 360.f, 380.f, false), "anti_secret_way : a platform with one spike behind it may be passed together");

            // two players as mini waves along given heights, past a corridor with an orb (y 30 to 90) under one with a portal
            // (y 120 to 200), on top of that blocks that stick out now and then
            struct Flight {
                std::function<float(float)> y1, y2;
                bool upperOrbs = false;
                bool lowerPortal = false;
                bool flip = false;  // the whole thing upside down
                bool solo = false;  // one player with two icons
                bool firstOnly = false;  // player 2 goes past the lower portal without taking it
            };
            auto skips = [&](Flight const& f) {
                World w;
                w.levelName = "anti_secret_lanes";
                w.length = 1500.f;
                w.twoPlayer = true;
                int uid = 1;
                auto const at = [&](float y) { return f.flip ? 600.f - y : y; };
                for (float x = 315.f; x <= 900.f; x += 30.f) {
                    for (float y : {15.f, 105.f, 215.f}) w.objs.push_back(makeBlock(uid++, x, at(y), Solid, 30.f, 30.f));
                }
                for (float x = 465.f; x <= 900.f; x += 120.f) w.objs.push_back(makeBlock(uid++, x, at(275.f), Solid, 30.f, 90.f));
                w.objs.push_back(makeBlock(uid++, 540.f, at(60.f), YellowJumpRing, 30.f, 30.f));
                if (f.upperOrbs) w.objs.push_back(makeBlock(uid++, 540.f, at(300.f), YellowJumpRing, 30.f, 30.f));
                Obj portal = makeBlock(uid++, 615.f, at(160.f), BallPortal, 20.f, 30.f);
                portal.id = 47;
                w.objs.push_back(portal);
                if (f.lowerPortal) {
                    portal = makeBlock(uid++, 610.f, at(60.f), ShipPortal, 20.f, 60.f);
                    portal.id = 13;
                    w.objs.push_back(portal);
                }
                w.build();
                int const lower = f.lowerPortal ? static_cast<int>(std::find_if(w.objs.begin(), w.objs.end(), [](Obj const& o) { return o.type == ShipPortal; }) - w.objs.begin()) : -1;
                Game g;
                setupGame(g, w);
                g.isDualMode = true;
                g.twoPlayerMode = !f.solo;
                g.p1.isDart = g.p2.isDart = true;
                g.p1.vehicleSize = g.p2.vehicleSize = 0.6f;
                search_impl::PortalRule rule;
                rule.build(w);
                search_impl::PortalRule::Near before;
                bool found = false;
                auto const place = [&](float x) {
                    g.p1.x = g.p2.x = x;
                    g.p1.y = at(f.y1(x));
                    g.p2.y = at(f.y2(x));
                };
                place(480.f);
                for (float x = 481.5f; x < 750.f; x += 1.5f, ++g.tick) {
                    rule.look(g, before);
                    place(x);
                    if (lower >= 0 && x > 600.f)
                        for (bool first : {true, false})
                            if ((first || !f.firstOnly) && (first ? f.y1 : f.y2)(x) < 90.f) (first ? g.osMut(lower).activatedByPlayer1 : g.osMut(lower).activatedByPlayer2) = true;
                    found = found || rule.missed(g, before) >= 0;
                }
                return found;
            };
            auto const along = [](float y) { return [y](float) { return y; }; };
            // under the portal, and level with it 7 units behind its end at 625
            float const halfWave = [] { Player p; p.isDart = true; p.vehicleSize = 0.6f; return p.x - playerRect(p).x; }();
            auto const dips = [&](float x) { return 130.f + std::min(40.f, std::fabs(x - 625.f - halfWave) * 6.f); };
            check(skips({dips, along(60.f)}), "anti_secret_way : a portal passed in a short dip is missed");
            check(skips({along(290.f), along(60.f)}) && skips({along(290.f), along(60.f), false, false, true}),
                  "anti_secret_way : flying over or under the structure is no way, also between the blocks that stick out");
            check(skips({along(60.f), along(50.f), false, true}) && skips({along(60.f), along(50.f), false, true, false, false, true}),
                  "anti_secret_way : two players in the corridor of one are found");
            check(skips({along(290.f), along(290.f), true}) && skips({along(290.f), along(60.f), true}) && skips({along(60.f), along(60.f)}),
                  "anti_secret_way : a portal both players left to the other one is missed");
            check(!skips({along(60.f), along(-60.f), false, false, false, true}) && skips({along(60.f), along(-60.f)}),
                  "anti_secret_way : only one player with two icons is excused by the way of the first one");
        }

        return check.failures;
    }

    // "apsim syntharchive": the archive search alone (completion, swift limits, slices, cancel) and as the way out of a dead end
    int cmdSynthArchive() {
        Checks check;
        // ship corridor with gates that open at the bottom and at the top in turn
        auto makeGates = [](float length, float spacing, float gap) {
            World w;
            w.levelName = "archive_gates";
            w.length = length;
            w.maxGameplayY = 2400.f;
            w.startX = 0.f;
            w.startY = 255.f;
            w.startMode = 1;
            int uid = 1;
            for (float x = 0.f; x <= length; x += 30.f) {
                w.objs.push_back(makeBlock(uid++, x, 135.f, Solid, 30.f, 30.f));
                w.objs.push_back(makeBlock(uid++, x, 375.f, Solid, 30.f, 30.f));
            }
            bool low = false;
            for (float x = 450.f; x < length - 300.f; x += spacing, low = !low) {
                float const h = 210.f - gap;  // between the floor (150) and the ceiling (360)
                w.objs.push_back(makeBlock(uid++, x, low ? 360.f - h / 2.f : 150.f + h / 2.f, Hazard, 20.f, h));
            }
            w.build();
            return w;
        };
        auto play = [](Game const& start, std::vector<uint8_t> const& inputs) {
            Game g = start;
            for (uint8_t b : inputs) {
                if (g.died || g.completed) break;
                stepTick(g, b);
            }
            return g;
        };
        auto seconds = [](auto t0) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };

        World const w = makeGates(1800.f, 330.f, 75.f);
        Game start;
        setupGame(start, w);
        World const brief = makeGates(1200.f, 330.f, 75.f);
        Game briefStart;
        setupGame(briefStart, brief);
        for (int threads : {1, 3}) {
            ArchiveOptions o;
            o.threads = threads;
            ArchiveSearch search(briefStart, o);
            ArchiveResult const r = search.run(0.0, nullptr, {}, 0, 20'000'000);
            Game const end = play(briefStart, r.inputs);
            check(r.completed && end.completed && !end.died && r.tick == end.tick && r.steps > 0,
                  threads == 1 ? "archive : completes, checked by replay" : "archive : completes on 3 threads");
        }

        // a closed wall: no route completes, the archive keeps what it reached
        World closed = makeGates(3000.f, 330.f, 75.f);
        for (float y = 165.f; y < 360.f; y += 30.f) closed.objs.push_back(makeBlock(9000 + static_cast<int>(y), 1100.f, y, Hazard, 30.f, 30.f));
        closed.build();
        Game closedStart;
        setupGame(closedStart, closed);
        {
            ArchiveOptions o;
            o.memoryMb = 32;
            ArchiveSearch search(closedStart, o);
            ArchiveResult const a = search.run(0.0, nullptr, {}, 0, 500'000);
            ArchiveResult const b = search.run(0.0, nullptr, {}, 0, 1'000'000);
            Game const end = play(closedStart, b.inputs);
            std::printf("  archive slices : %d ticks x %.1f, then %d ticks x %.1f done=%d steps %lld -> %lld ; replay x %.1f dead=%d\n", a.tick, a.x,
                        b.tick, b.x, b.completed, a.steps, b.steps, end.p1.x, end.died);
            check(!b.completed && !end.died && b.tick >= a.tick && b.steps > a.steps && b.x > 900.f && b.x < 1100.f && end.p1.x == b.x,
                  "archive : goes on in slices and stops at a closed wall");

            std::vector<std::vector<uint8_t>> const routes = search.routes(40);
            std::set<std::vector<uint8_t>> const distinct(routes.begin(), routes.end());
            ArchiveSearch again(closedStart, o);
            for (auto const& r : routes) again.addRoute(r);
            std::atomic<bool> stopped{true};
            ArchiveResult const kept = again.run(0.0, &stopped);
            check(!routes.empty() && distinct.size() == routes.size() && routes.front().size() >= routes.back().size() &&
                          kept.inputs.size() == routes.front().size(),
                  "archive : its routes are distinct, furthest first, and rebuild it");

            std::atomic<bool> cancel{false};
            std::chrono::steady_clock::time_point asked;
            std::thread stopper([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                asked = std::chrono::steady_clock::now();
                cancel = true;
            });
            (void)search.run(0.0, &cancel);
            double const late = seconds(asked);
            stopper.join();
            // 50 ms are the goal, a loaded machine needs some room
            check(late < 0.15, "archive : a cancelled run stops at once");
        }

        // swifts: never more than the limits allow, none when they are off
        {
            World orbs = makeGates(1500.f, 330.f, 90.f);
            for (int k = 0; k < 12; ++k) orbs.objs.push_back(makeBlock(8000 + k, 200.f + 25.f * static_cast<float>(k), 255.f, YellowJumpRing, 30.f, 30.f));
            orbs.build();
            // an orb that fires on every tick with a new press does not need the bucket, a normal one does
            World multi = orbs;
            for (Obj& o : multi.objs) o.multiActivate = o.type == YellowJumpRing;
            multi.build();
            auto routesWith = [](World const& level, SwiftLimits const& limits, int maxCps) {
                Game from;
                setupGame(from, level);
                ArchiveOptions o;
                o.swift = limits;
                o.maxCps = maxCps;
                o.maxRate = 0.0;
                // every second flood goes without swifts, and the first one may complete the level
                std::vector<std::vector<uint8_t>> out;
                for (o.seed = 1; o.seed <= 4; ++o.seed) {
                    ArchiveSearch search(from, o);
                    (void)search.run(0.0, nullptr, {}, 0, 800'000);
                    for (auto& route : search.routes(200)) out.push_back(std::move(route));
                }
                return out;
            };
            using Routes = std::vector<std::vector<uint8_t>>;
            // most swifts and most presses in one tick on a route
            auto most = [](Routes const& routes) {
                std::pair<int, int> out{0, 0};
                for (auto const& r : routes) {
                    int swifts = 0;
                    uint8_t held = 0;
                    for (uint8_t b : r) {
                        swifts += swiftOf(b) != nullptr;
                        out.second = std::max(out.second, pressesInTick(b, 0, held & 1));
                        held = b & 3;
                    }
                    out.first = std::max(out.first, swifts);
                }
                return out;
            };
            auto within = [](Routes const& routes, SwiftRules const& rules, bool freeRuns) {
                return std::all_of(routes.begin(), routes.end(), [&](auto const& r) { return withinClickRules(r, rules, 0, freeRuns); });
            };
            SwiftLimits const few{true, 2, 2, 4.0};
            Routes const limited = routesWith(orbs, few, 10);
            check(within(limited, SwiftRules(few, orbs.tps, 10), false) && most(limited).first > 0 &&
                          !within(routesWith(orbs, few, 0), SwiftRules(few, orbs.tps, 10), false),
                  "archive : swifts stay within the burst, the presses a tick and the clicks per second");
            check(most(routesWith(orbs, SwiftLimits{false}, 10)).first == 0, "archive : no swifts when they are off");
            SwiftLimits const one{true, 3, 1, 0.0};
            Routes const freeRuns = routesWith(multi, one, 10);
            check(most(routesWith(orbs, one, 10)).first == 1 && most(freeRuns).first > 1 &&
                          within(freeRuns, SwiftRules(one, multi.tps, 10), true),
                  "archive : a multi activate orb takes swifts past the burst budget, not past the clicks per second");

            // five orbs on one spot: as many presses in a tick as the setting allows
            World pile = makeGates(1500.f, 330.f, 90.f);
            for (int k = 0; k < 5; ++k) pile.objs.push_back(makeBlock(8000 + k, 250.f, 255.f, YellowJumpRing, 90.f, 90.f));
            pile.build();
            SwiftLimits many;
            many.maxPressesPerTick = kMaxPressesPerTick;
            check(most(routesWith(pile, many, 60)).second == kMaxPressesPerTick && most(routesWith(pile, SwiftLimits{}, 60)).second == 3,
                  "archive : up to 5 presses in a tick when the setting allows them");
        }

        // a beam too narrow for the gates gives up, the archive takes over in the time left
        {
            SearchOptions so;
            so.beamWidth = 1;
            so.maxBeamWidth = 1;
            so.maxSteps = 10'000'000;
            so.threads = 1;
            so.archive = false;
            SearchResult const alone = searchPath(start, so);
            so.archive = true;
            SearchResult const both = searchPath(start, so);
            Game const end = play(start, both.inputs);
            std::printf("  archive fallback : beam alone ok=%d (%s) ; with the archive ok=%d (%s), %d run(s), %d prefix(es)\n", alone.success,
                        alone.why.c_str(), both.success, both.why.c_str(), both.stats.archiveRuns, both.stats.archiveHandOffs);
            check(!alone.success && alone.stats.archiveRuns == 0 && both.success && both.stats.archiveRuns > 0 && end.completed &&
                          !end.died && both.endTick == end.tick,
                  "archive_fallback : completes a level the beam gives up on");
        }
        return check.failures;
    }

    // swift inputs: file formats, limits, and the passes that change a finished route
    int cmdSynthSwift() {
        Checks check;
        std::vector<uint8_t> const route = parseRoute("00{hr}0{hrh}11{rh}1{rhr}0000{hr,hrh}2{,rh}2{hr}03{hrh,rhr}10");
        check(routeText(route) == "00{hr}0{hrh}11{rh}1{rhr}0000{hr,hrh}2{,rh}2{hr}03{hrh,rhr}10",
              "swift : route text round trip");
        std::vector<uint8_t> const plain = parseRoute("0011003322110");
        auto viaGdr = [](std::vector<uint8_t> const& r) {
            ap::jsonl::Value v;
            return ap::jsonl::Parser(gdrInputs(r)).parse(v) ? routeOfGdr(&v, static_cast<int>(r.size())) : std::vector<uint8_t>{};
        };
        check(viaGdr(route) == route && viaGdr(plain) == plain, "swift : GDR round trip");
        check(gdrInputs(parseRoute("0{hrh}1")) == "[{\"frame\":1,\"btn\":1,\"2p\":false,\"down\":true},"
                                                  "{\"frame\":1,\"btn\":1,\"2p\":false,\"down\":false},"
                                                  "{\"frame\":1,\"btn\":1,\"2p\":false,\"down\":true}]",
              "swift : GDR keeps the order inside a frame");
        check(countPresses(parseRoute("00{hr}0{hrh}111{rh}1{rhr}0")) == 5 && countPresses(plain) == 4, "swift : press count");

        SwiftLimits limits;
        SwiftRules const rules(limits, 240.0, 12);
        auto within = [&](std::string const& text) { return withinClickRules(parseRoute(text), rules); };
        auto many = [](int count, int gap) {
            std::string text;
            for (int i = 0; i < count; ++i) text += "{hr}0" + std::string(static_cast<size_t>(gap - 1), '0');
            return text;
        };
        check(within("{hrhrh}1") && !within("{hrhrhrh}1") && !within("{hrhrhrhr}0"), "swift : presses in one tick");
        check(within(many(4, 1)) && !within(many(5, 1)) && within(many(12, 15)) && !within(many(13, 15)),
              "swift : burst and clicks per second");
        SwiftRules const fast(limits, 240.0, 60);
        check(withinClickRules(parseRoute(many(100, 15)), fast) && !withinClickRules(parseRoute(many(100, 5)), fast),
              "swift : swifts per second");
        check(!within(many(4, 1) + "0000101010101010101010") && !within("1010101010101010101010101010"),
              "swift : a second with a swift keeps the click limit");

        // the rules of the Impossible Levels List: 16 clicks a second, 3 a tick, 48 per second over 5 or more in a row
        {
            SwiftRules const ill(SwiftLimits{}, 240.0, 16, 48.0);
            auto fits = [&](std::string const& text, SwiftRules const& r) { return withinClickRules(parseRoute(text), r, 0, true); };
            auto clicks = [](int count, int gap) {
                std::string text;
                for (int i = 0; i < count; ++i) text += "1" + std::string(static_cast<size_t>(gap - 1), '0');
                return text;
            };
            std::string const second = clicks(15, 5);  // 75 ticks
            check(fits(clicks(100, 15), ill) && !fits(clicks(17, 14) + clicks(1, 15), ill), "clicks : a steady 16 a second, not 17");
            check(!fits(second + "1" + std::string(163, '0') + "1", ill) && fits(second + "1" + std::string(164, '0') + "01", ill),
                  "clicks : the second is exact to the tick");
            check(fits(clicks(16, 5), ill) && !fits(clicks(5, 5), SwiftRules(SwiftLimits{}, 240.0, 16, 47.0)) &&
                          fits(clicks(4, 2), ill) && !fits(clicks(4, 2) + "1", ill) && fits("{hrhr}1" + std::string(18, '1') + "0{hrhr}0", ill) &&
                          !fits("{hrhr}1" + std::string(17, '1') + "0{hrhr}0", ill),
                  "clicks : 48 per second over 5 or more in a row");
            check(fits(clicks(200, 2), SwiftRules(SwiftLimits{}, 240.0, 0)) && ticksWithinRules(parseRoute(clicks(5, 2)), ill, 0, true) == 8,
                  "clicks : 0 is no limit, and a route is cut at the click that breaks one");
            SwiftRules const low(SwiftLimits{}, 60.0, 16, 48.0);
            check(fits("101010101", low) && !fits("{hr}0{hr}0{hr}0{hr}0{hr}0", low), "clicks : the same rates at 60 TPS");
            // both players have their own clicks
            std::string both;
            for (int i = 0; i < 100; ++i) both += i % 2 ? "20000000" : "1000000";
            check(fits(both, ill), "clicks : each player has its own count");
        }

        // a flat level, its end reached with any input
        World w;
        w.levelName = "swift_passes";
        w.length = 1500.f;
        w.maxGameplayY = 2400.f;
        w.startX = 0.f;
        w.startY = 105.f;
        w.objs.push_back(makeBlock(1, 700.f, 105.f, Hazard, 6.f, 12.f));
        for (int i = 0; i < 50; ++i) w.objs.push_back(makeBlock(200 + i, 30.f * static_cast<float>(i), 75.f));
        w.build();
        Game start;
        setupGame(start, w);
        auto finishes = [&](std::vector<uint8_t> const& r) {
            Game g = start;
            for (uint8_t b : r) {
                if (g.died || g.completed) break;
                stepTick(g, b);
            }
            return g.completed && !g.died;
        };
        SearchOptions so;
        so.beamWidth = 60;
        so.maxSteps = 5'000'000;
        so.threads = 1;
        SearchResult const sr = searchPath(start, so);
        check(sr.success && std::all_of(sr.inputs.begin(), sr.inputs.end(), [](uint8_t b) { return b <= 3; }),
              "swift : an easy level gets a plain route");
        auto swiftsOf = [](std::vector<uint8_t> const& r) {
            std::vector<std::string> out;
            uint8_t held = 0;
            for (uint8_t b : r) {
                if (SwiftSeq const* s = swiftOf(b)) out.push_back(std::to_string(held) + s->p1 + std::to_string(b & 3));
                held = b & 3;
            }
            return out;
        };
        // the jump over the spike as a swift, a useless one, and a sloppy tap
        std::vector<uint8_t> busy = sr.inputs;
        size_t press = 0;
        while (press < busy.size() && !(busy[press] & 1)) ++press;
        for (size_t t = press; t < busy.size(); ++t) busy[t] = 0;
        if (press < busy.size()) busy[press] = swiftCode("hr", "");
        bool const jumpOk = press + 60 < busy.size() && finishes(busy);
        if (jumpOk) busy[press + 20] = swiftCode("hr", "");
        int removed = 0;
        std::vector<uint8_t> const tidy = tidyPlan(start, busy, 240.0, &removed);
        check(jumpOk && finishes(busy) && finishes(tidy) && removed == 1 && swiftsOf(tidy).size() == 1,
              "swift : tidy drops the useless one, keeps a jump");
        if (jumpOk) busy[press + 30] = 1, busy[press + 31] = 1;
        for (bool recovery : {false, true}) {
            RobustOptions ro;
            ro.recoverySafe = recovery;
            ro.tps = 240.0;
            std::vector<uint8_t> const centered = robustifyPlan(start, busy, ro);
            check(jumpOk && finishes(centered) && swiftsOf(centered) == swiftsOf(busy), "swift : centering keeps them in order");
        }

        // a multi-activate orb fires on every tick with a new press
        World orbs = w;
        for (int i = 0; i < 2; ++i) {
            Obj orb = makeEffect(100 + i, 36, YellowJumpRing, 400.f + 600.f * static_cast<float>(i), 135.f, 90.f, 90.f);
            orb.multiActivate = i == 0;
            orbs.objs.push_back(orb);
        }
        orbs.build();
        for (bool multi : {true, false}) {
            Game g;
            setupGame(g, orbs);
            g.noclip = true;
            int const uid = multi ? 100 : 101;
            while (g.p1.touchingRings.count(uid) == 0 && !g.completed) stepTick(g, 0);
            int fired = 0;
            PressMeter meter;
            int allowed = 0;
            for (int i = 0; i < 8; ++i) {
                bool const touched = g.p1.touchingRings.count(uid) != 0;
                int const worth = multiOrbPresses(g, g.p1);
                bool const free = worth > 0;
                if (free && swiftUse(g.p1, i > 0, false, worth).presses >= 1 && meter.allows(g.tick, 1, true, rules, free)) ++allowed;
                meter.note(g.tick, 1, true, rules);
                stepTick(g, i == 0 ? 1 : static_cast<uint8_t>(1 | swiftCode("rh", "")));
                if (touched && std::fabs(g.p1.yVelocity) > 5.0) ++fired;
            }
            std::printf("  %s orb : fired on %d of 8 ticks, swifts allowed on %d\n", multi ? "multi-activate" : "plain", fired, allowed);
            check(multi ? fired == 8 && allowed == 8 : fired <= 1 && allowed == 0,
                  multi ? "swift : a multi-activate orb fires on consecutive ticks, past the burst budget"
                        : "swift : a plain orb fires once and gets no free run");
        }
        // on the ground: which orbs need a third press in the tick for their second firing
        {
            bool ok = true;
            for (int type : {YellowJumpRing, PinkJumpRing, RedJumpRing, GravityRing, GravityDashRing, DropRing, CustomRing, DashRing}) {
                World floor = w;
                Obj orb = makeEffect(100, 36, type, 400.f, 105.f, 60.f, 60.f);
                orb.multiActivate = true;
                floor.objs.push_back(orb);
                floor.build();
                Game g;
                setupGame(g, floor);
                while (g.p1.touchingRings.count(100) == 0 && !g.completed) stepTick(g, 0);
                int const want = type == DropRing || type == CustomRing || type == DashRing ? 3 : 2;
                SwiftTable table;
                table.fill(kMaxPressesPerTick);
                SwiftLimits five;
                five.maxPressesPerTick = kMaxPressesPerTick;
                int offered = 0;
                offerSwifts(g, false, false, table, SwiftRules(five, 240.0, 60), PressMeters{}, g.tick, [](int, bool) { return true; },
                            [&](uint8_t b) { offered = std::max(offered, pressesInTick(b, 0, false)); });
                ok = ok && g.p1.isOnGround && multiOrbPresses(g, g.p1) == want && offered == want;
                g.p1.isOnGround = false;
                ok = ok && multiOrbPresses(g, g.p1) == 2;
            }
            check(ok, "swift : a multi-activate orb gets 2 presses a tick, on the ground 3 for drop, custom and dash orbs");
        }
        PressMeter spent;
        for (int t = 0; t < 12; ++t) spent.note(t, 1, true, rules);
        check(!spent.allows(12, 1, true, rules, true) && !PressMeter().allows(0, 4, true, rules, true),
              "swift : a free run keeps the click and press limits");

        // no way through: the search tries swifts before it gives up, within the limits
        World wall = w;
        for (int i = 0; i < 40; ++i) wall.objs.push_back(makeBlock(10 + i, 900.f, 105.f + 30.f * static_cast<float>(i), Hazard));
        for (int i = 0; i < 4; ++i) wall.objs.push_back(makeEffect(100 + i, 36, YellowJumpRing, 800.f + 8.f * static_cast<float>(i), 135.f, 36.f, 36.f));
        wall.build();
        Game blocked;
        setupGame(blocked, wall);
        so.maxSteps = 500'000;
        for (bool on : {true, false}) {
            so.swift.on = on;
            SearchResult const none = searchPath(blocked, so);
            check(!none.success && withinClickRules(none.inputs, SwiftRules(so.swift, 240.0, so.maxCps, so.maxRate), 0, true), "swift : search keeps the limits");
        }
        return check.failures;
    }

    std::atomic<bool> g_campaignStop{false};

    std::string clockText(double seconds) {
        long const s = static_cast<long>(seconds);
        char text[32];
        std::snprintf(text, sizeof text, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
        return text;
    }

    // "apsim campaign": long search on one level with checkpoints, Ctrl-C stops it cleanly
    int cmdCampaign(int argc, char** argv) {
        char const* const usage =
                "usage: apsim campaign <level.objects.jsonl> --dir D [--tps T] [--hours H] [--threads N] [--memory MB] "
                "[--seed N] [--no-swift] [--no-anti-secret-way] [--find-secret-ways] [--max-presses N] [--max-cps N] [--max-rate N] [--resume]\n";
        if (argc < 3) {
            std::fputs(usage, stderr);
            return 2;
        }
        CampaignOptions opt;
        bool secretWays = false;
        std::string dir;
        double tps = 240.0;
        for (int i = 3; i < argc; ++i) {
            auto is = [&](char const* flag) { return !std::strcmp(argv[i], flag); };
            if (is("--resume")) opt.resume = true;
            else if (is("--no-swift")) opt.swift.on = false;
            else if (is("--anti-secret-way")) opt.beam.antiSecretWay = true;
            else if (is("--no-anti-secret-way")) opt.beam.antiSecretWay = false;
            else if (is("--find-secret-ways")) secretWays = opt.beam.antiSecretWay = true;
            else if (i + 1 >= argc) {
                std::fputs(usage, stderr);
                return 2;
            } else if (is("--tps")) tps = std::atof(argv[++i]);
            else if (is("--hours")) opt.maxSeconds = std::atof(argv[++i]) * 3600.0;
            else if (is("--threads")) opt.threads = std::max(1, std::atoi(argv[++i]));
            else if (is("--memory")) opt.memoryMb = static_cast<size_t>(std::max(128, std::atoi(argv[++i])));
            else if (is("--seed")) opt.seed = std::strtoull(argv[++i], nullptr, 10);
            else if (is("--max-presses")) opt.swift.maxPressesPerTick = std::atoi(argv[++i]);
            else if (is("--max-cps")) opt.beam.maxCps = std::atoi(argv[++i]);
            else if (is("--max-rate")) opt.beam.maxRate = std::atof(argv[++i]);
            else if (is("--dir")) dir = argv[++i];
            else {
                std::fputs(usage, stderr);
                return 2;
            }
        }
        if (dir.empty() || !(tps > 0.0)) {
            std::fputs(usage, stderr);
            return 2;
        }
        World w;
        std::string err;
        if (!loadLevel(argv[2], w, &err)) {
            std::fprintf(stderr, "level : %s\n", err.c_str());
            return 1;
        }
        applyModFrames(w, 0);
        w.setTps(tps);
        Game start;
        setupGame(start, w);
        opt.file = campaignFile(dir, start);
        opt.log = [](std::string const& text) { std::printf("campaign : %s\n", text.c_str()); std::fflush(stdout); };
        auto print = [](CampaignStatus const& s) {
            std::printf("%s  best %.2f%%  wall tick %d x %.0f  no progress %s  walls passed %d  routes %d  %s  %.0fk steps/s%s%s\n",
                        clockText(s.elapsed).c_str(), s.percent, s.tick, static_cast<double>(s.x), clockText(s.sinceProgress).c_str(),
                        s.walls, s.routes, s.archive ? "archive" : "beam", s.stepsPerSecond / 1000.0,
                        s.saveError.empty() ? "" : "  NOT SAVED: ", s.saveError.c_str());
            std::fflush(stdout);
        };
        int seconds = 0;
        opt.progress = [&](CampaignStatus const& s) { if (++seconds % 30 == 0) print(s); };
        std::printf("campaign : %s (%d) at %g TPS, checkpoint %s\n", w.levelName.c_str(), w.levelId, w.tps, opt.file.string().c_str());
        std::fflush(stdout);
        std::signal(SIGINT, [](int) { g_campaignStop = true; });
        std::signal(SIGTERM, [](int) { g_campaignStop = true; });
        CampaignResult const r = runCampaign(start, opt, &g_campaignStop);
        if (!r.started) {
            std::fprintf(stderr, "campaign : not started, %s (%s left as it is)\n", r.error.c_str(), opt.file.string().c_str());
            return 1;
        }
        print(r.status);
        std::filesystem::path route = opt.file;
        route.replace_extension(".route.txt");
        std::ofstream(route) << routeText(r.inputs) << "\n";
        if (r.completed)
            for (auto const& way : secretWays ? searchSecretWays(start, r.inputs, opt.beam, &g_campaignStop) : findSecretWays(start, r.inputs))
                std::printf("secret way : %s\n", secretWayText(way).c_str());
        std::printf("campaign : %s, route in %s\n", r.completed ? "COMPLETE" : "stopped", route.string().c_str());
        return r.completed ? 0 : 3;
    }

    // checkpoint files and resuming of the long search
    int cmdSynthCampaign() {
        Checks checks;
        auto check = [&](char const* what, bool ok, std::string const& detail = {}) {
            checks(ok, (ok || detail.empty() ? std::string(what) : what + (" (" + detail + ")")).c_str());
        };
        namespace fs = std::filesystem;
        fs::path const dir = fs::temp_directory_path() / ("apsim-campaign-" + std::to_string(std::random_device{}()));
        fs::create_directories(dir);
        // cube run with a spike every 400 units, or a wall nothing passes at `wallX`
        auto build = [](World& w, float wallX) {
            w.levelName = "campaign";
            w.levelId = 77;
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            int uid = 1;
            for (float x = 500.f; x < 2600.f; x += 400.f) w.objs.push_back(makeBlock(uid++, x, 105.f, Hazard, 20.f, 30.f));
            if (wallX > 0.f)
                for (float y = 0.f; y < 2400.f; y += 30.f) w.objs.push_back(makeBlock(uid++, wallX, y, Hazard, 30.f, 30.f));
            w.build();
        };
        auto read = [](fs::path const& p) {
            std::ifstream in(p, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        auto write = [](fs::path const& p, std::string const& text) { std::ofstream(p, std::ios::binary) << text; };

        World open, walled;
        build(open, 0.f);
        build(walled, 1600.f);
        Game startOpen, startWalled;
        setupGame(startOpen, open);
        setupGame(startWalled, walled);

        fs::path const file = campaignFile(dir, startWalled);
        CampaignCheckpoint c;
        c.levelId = 77;
        c.levelName = "two\nlines";
        c.levelHash = campaignLevelHash(startWalled);
        c.elapsed = 3725.25;
        c.sinceProgress = 60.5;
        c.steps = 123456789012LL;
        c.walls = 4;
        c.wallDepth = 5.125;
        c.byTick = true;
        c.fails = {3, 9};
        c.spent = {12.5, 40.0};
        c.passes = {1.8, 0.64};
        c.routes = {parseRoute("0011{hr}01{rh}1"), parseRoute("0101{hrh,rh}3")};
        CampaignCheckpoint d;
        std::string err;
        check("round trip : saved", saveCheckpoint(file, c, &err), err);
        check("round trip : loaded", loadCheckpoint(file, startWalled, d, &err) == CheckpointLoad::Ok, err);
        check("round trip : same content",
              d.levelName == "two lines" && d.elapsed == c.elapsed && d.sinceProgress == c.sinceProgress && d.steps == c.steps &&
                      d.walls == c.walls && d.wallDepth == c.wallDepth && d.byTick && d.fails == c.fails && d.spent == c.spent &&
                      d.passes == c.passes && d.routes == c.routes);
        check("round trip : no temp file left", !fs::exists(fs::path(file) += ".tmp"));

        std::string const good = read(file);
        CampaignCheckpoint untouched;
        check("other level : refused", loadCheckpoint(file, startOpen, untouched) == CheckpointLoad::OtherLevel);
        World fast = walled;
        fast.setTps(480.0);
        Game startFast;
        setupGame(startFast, fast);
        check("other TPS : refused", loadCheckpoint(file, startFast, untouched) == CheckpointLoad::OtherLevel);

        World withItem = walled;
        withItem.persistentItems = {{10, 1}};
        Game startItem;
        setupGame(startItem, withItem);
        check("persistent items : hash changes and checkpoint refused",
              campaignLevelHash(startItem) != c.levelHash &&
                      loadCheckpoint(file, startItem, untouched) == CheckpointLoad::OtherLevel);

        World withItem2 = walled;
        withItem2.persistentItems = {{10, 2}};
        Game startItem2;
        setupGame(startItem2, withItem2);
        check("persistent items : different value changes hash",
              campaignLevelHash(startItem2) != campaignLevelHash(startItem));

        World orderedA = walled;
        orderedA.persistentItems = {{10, 1}, {20, 3}};
        World orderedB = walled;
        orderedB.persistentItems = {{20, 3}, {10, 1}};
        Game startOrdA, startOrdB;
        setupGame(startOrdA, orderedA);
        setupGame(startOrdB, orderedB);
        check("persistent items : order does not change hash",
              campaignLevelHash(startOrdA) == campaignLevelHash(startOrdB));

        World withTimer = walled;
        withTimer.persistentTimers = {{10, 0.0}};
        Game startTimer;
        setupGame(startTimer, withTimer);
        check("persistent timers : hash changes and checkpoint refused",
              campaignLevelHash(startTimer) != c.levelHash &&
                      campaignLevelHash(startTimer) != campaignLevelHash(startItem) &&
                      loadCheckpoint(file, startTimer, untouched) == CheckpointLoad::OtherLevel);

        World withTimer2 = walled;
        withTimer2.persistentTimers = {{10, 1.5}};
        Game startTimer2;
        setupGame(startTimer2, withTimer2);
        check("persistent timers : different value changes hash",
              campaignLevelHash(startTimer2) != campaignLevelHash(startTimer));

        World otherAttempts = walled;
        otherAttempts.attempts = 99;
        Game startAttempts;
        setupGame(startAttempts, otherAttempts);
        check("attempts : does not change hash",
              campaignLevelHash(startAttempts) == c.levelHash &&
                      loadCheckpoint(file, startAttempts, d) == CheckpointLoad::Ok);

        {
            CampaignOptions mismatchOpt;
            mismatchOpt.file = file;
            mismatchOpt.resume = true;
            mismatchOpt.memoryMb = 256;
            mismatchOpt.threads = 1;
            mismatchOpt.maxSteps = 100'000;
            CampaignResult const mr = runCampaign(startItem, mismatchOpt);
            check("persistent items : campaign refuses mismatch and keeps file",
                  !mr.started && mr.load == CheckpointLoad::OtherLevel && read(file) == good);
        }

        int accepted = 0;
        for (size_t cut = 0; cut < good.size(); cut += 7) {
            write(file, good.substr(0, cut));
            accepted += loadCheckpoint(file, startWalled, untouched) != CheckpointLoad::Corrupt;
        }
        for (size_t i = 0; i < good.size(); i += 5) {
            std::string bad = good;
            bad[i] = static_cast<char>(bad[i] ^ 1);
            write(file, bad);
            accepted += loadCheckpoint(file, startWalled, untouched) != CheckpointLoad::Corrupt;
        }
        check("corrupt : every cut or changed file refused", accepted == 0, std::to_string(accepted) + " accepted");
        check("corrupt : output not touched", untouched.routes.empty() && untouched.steps == 0);

        CampaignOptions opt;
        opt.file = file;
        opt.resume = true;
        opt.memoryMb = 256;
        opt.threads = 1;
        opt.maxSteps = 500'000;
        std::string const broken = good.substr(0, good.size() / 2);
        write(file, broken);
        CampaignResult r = runCampaign(startWalled, opt);
        check("corrupt : campaign refuses and leaves the file", !r.started && !r.error.empty() && read(file) == broken);
        opt.resume = false;
        r = runCampaign(startWalled, opt);
        check("new search : old file set aside", r.started && read(fs::path(file) += ".old1") == broken);

        // stopped at the wall, then resumed
        size_t const best = r.inputs.size();
        check("wall : stopped before it", !r.completed && r.status.x > 1400.f && r.status.x < 1600.f, "x " + std::to_string(r.status.x));
        double const elapsed = r.status.elapsed;
        opt.resume = true;
        std::atomic<bool> stop{true};
        r = runCampaign(startWalled, opt, &stop);
        check("resume : stopped while loading keeps the file", loadCheckpoint(file, startWalled, d) == CheckpointLoad::Ok && !d.routes.empty() && d.routes[0].size() == best);
        opt.maxSteps = 250'000;
        r = runCampaign(startWalled, opt);
        check("resume : keeps the best route", r.resumed && r.inputs.size() >= best);
        check("resume : time adds up", r.status.elapsed > elapsed);
        check("resume : saved again", loadCheckpoint(file, startWalled, d) == CheckpointLoad::Ok && d.routes.front() == r.inputs);

        // stopped in the middle of its first run: what that run found is kept
        opt.file = dir / "stopped.campaign";
        opt.maxSteps = 10'000'000;
        stop = false;
        opt.onRoute = [&](std::vector<uint8_t> const& route) { stop = stop || route.size() > 300; };
        r = runCampaign(startWalled, opt, &stop);
        opt.onRoute = nullptr;
        check("stop : the interrupted run's route is kept", stop && r.status.steps < opt.maxSteps && r.status.x > 200.f && loadCheckpoint(opt.file, startWalled, d) == CheckpointLoad::Ok && d.routes.front() == r.inputs, "x " + std::to_string(r.status.x));
        opt.file = file;
        opt.maxSteps = 250'000;
        loadCheckpoint(file, startWalled, d);

        // a saved route that dies earlier than it says: go on, but keep the old file
        c.routes = {d.routes.front()};
        c.routes.front().insert(c.routes.front().end(), 2000, 0);
        saveCheckpoint(file, c);
        std::string const stale = read(file);
        r = runCampaign(startWalled, opt);
        check("stale route : old file kept", r.resumed && r.inputs.size() >= best && read(fs::path(file) += ".old2") == stale);

        // a saved route with more clicks than allowed now: only its start is used, and the old file is kept
        {
            CampaignCheckpoint busy = c;
            busy.routes = {d.routes.front()};
            for (size_t t = 0; t < 40; ++t) busy.routes.front()[t] = t % 2;
            opt.file = dir / "busy.campaign";
            saveCheckpoint(opt.file, busy);
            r = runCampaign(startWalled, opt);
            check("click limits : a saved route is cut where it breaks them",
                  r.resumed && fs::exists(fs::path(opt.file) += ".old1") &&
                          withinClickRules(r.inputs, SwiftRules(opt.swift, startWalled.world->tps, opt.beam.maxCps, opt.beam.maxRate), 0, true));
        }

        opt.file = campaignFile(dir, startOpen) += ".open";
        opt.maxSteps = 10'000'000;
        r = runCampaign(startOpen, opt);
        Game g = startOpen;
        for (uint8_t b : r.inputs) stepTick(g, b);
        check("open level : completes and replays", r.completed && g.completed && !g.died);
        r = runCampaign(startOpen, opt);
        check("open level : resume returns the finished route", r.completed && r.alreadyComplete && r.resumed && r.status.steps > 0);

        std::error_code ec;
        fs::remove_all(dir, ec);
        std::printf("%s (%d failed check(s))\n", checks.failures ? "synthcampaign : FAILED" : "synthcampaign : OK", checks.failures);
        return checks.failures;
    }

    // gzip of `text` followed by `spaces` line ends: a stored block, then repeats of the last byte in the fixed code
    std::string gzipPadded(std::string const& text, size_t spaces) {
        std::string out("\x1f\x8b\x08\0\0\0\0\0\0\xff", 10);
        uint32_t acc = 0;
        int have = 0;
        auto put = [&](uint32_t value, int n) {
            acc |= value << have;
            for (have += n; have >= 8; have -= 8, acc >>= 8) out.push_back(static_cast<char>(acc & 0xffu));
        };
        auto code = [&](uint32_t huffman, int n) {  // Huffman codes go in from their highest bit
            while (n-- > 0) put((huffman >> n) & 1u, 1);
        };
        std::string const head = text + "\n";
        put(0, 8);  // not the last block, stored
        put(static_cast<uint32_t>(head.size()), 16);
        put(static_cast<uint32_t>(head.size()) ^ 0xffffu, 16);
        for (char ch : head) put(static_cast<uint8_t>(ch), 8);
        put(3, 3);  // the last block, fixed codes
        for (size_t n = 0; n < spaces / 258; ++n) {
            code(0xc5, 8);  // 258 bytes
            code(0, 5);     // from 1 back
        }
        code(0, 7);
        put(0, 7);
        out.append(8, '\0');  // checksum and size, not read
        return out;
    }

    // rules that only a search, a resume or a big file can break
    int cmdSynthRules() {
        Checks check;
        namespace fs = std::filesystem;
        fs::path const dir = fs::temp_directory_path() / ("apsim-rules-" + std::to_string(std::random_device{}()));
        fs::create_directories(dir);

        // the clicks before the start of a search count for its limits
        {
            World w;
            w.length = 600.f;
            w.maxGameplayY = 2400.f;
            w.startY = 105.f;
            w.objs.push_back(makeBlock(1, 90.f, 105.f, Hazard, 6.f, 12.f));
            w.build();
            Game g;
            setupGame(g, w);
            SearchOptions so;
            so.threads = 1;
            so.maxSteps = 200'000;
            bool const alone = searchPath(g, so).success;
            for (int t = 0; t < 160; ++t) so.priorInputs.push_back(t % 10 < 5);
            check(alone && !searchPath(g, so).success, "click limits : the clicks before the start count");
        }

        // two players with a button each: of two portals side by side, each player has to take one
        auto twoPlayers = [](float upperY) {
            World w;
            w.levelName = "pair";
            w.levelId = 78;
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startY = 105.f;
            w.twoPlayer = true;
            w.objs.push_back(makeEffect(1, 286, DualPortal, 300.f, 150.f, 30.f, 90.f));
            w.objs.push_back(makeEffect(2, 47, BallPortal, 600.f, 105.f, 30.f, 30.f));
            w.objs.push_back(makeEffect(3, 47, BallPortal, 600.f, upperY, 30.f, 30.f));
            for (int i = 0; i < 100; ++i) w.objs.push_back(makeBlock(10 + i, 15.f + 30.f * static_cast<float>(i), 255.f));
            w.build();
            return w;
        };
        std::vector<uint8_t> const idle(600, 0);
        World const taken = twoPlayers(225.f), left = twoPlayers(150.f);
        Game startTaken, startLeft;
        setupGame(startTaken, taken);
        setupGame(startLeft, left);
        size_t const cut = search_impl::ticksWithPortals(startLeft, idle, false);
        check(search_impl::ticksWithPortals(startTaken, idle, false) == idle.size() && cut > 300 && cut < idle.size(),
              "portals : each player takes one of a pair");
        {
            CampaignCheckpoint c;
            c.levelId = 78;
            c.levelHash = campaignLevelHash(startLeft);
            c.routes = {idle};
            CampaignOptions opt;
            opt.file = dir / "pair.campaign";
            opt.resume = true;
            opt.memoryMb = 128;
            opt.maxSteps = 1;
            bool const saved = saveCheckpoint(opt.file, c);
            CampaignResult const r = runCampaign(startLeft, opt);
            check(saved && r.resumed && fs::exists(fs::path(opt.file) += ".old1") &&
                          search_impl::ticksWithPortals(startLeft, r.inputs, false) == r.inputs.size(),
                  "portals : a saved route is cut where it misses one");
        }

        // a moving portal that overtakes the player counts as passed
        auto overtaken = [&](float move) {
            World w;
            w.length = 3000.f;
            w.maxGameplayY = 2400.f;
            w.startY = 105.f;
            w.hasTriggerData = true;
            Obj trigger = makeEffect(1, ObjId::MoveTrigger, Modifier, 60.f, 700.f, 30.f, 30.f);
            trigger.trigger = true;
            auto& params = w.trigMut(trigger);
            params.targetGroup = 1;
            params.duration = 2.f;
            params.mvX = move;
            w.objs.push_back(trigger);
            Obj portal = makeEffect(2, 13, ShipPortal, -100.f, 195.f, 34.f, 60.f);
            w.addGroup(portal, 1);
            w.objs.push_back(portal);
            w.build();
            analyzeTriggers(w);
            w.build();
            Game g;
            setupGame(g, w);
            return search_impl::ticksWithPortals(g, std::vector<uint8_t>(600, 0), true);
        };
        size_t const at = overtaken(1500.f);
        check(at < 300 && overtaken(0.f) == 600, "portals : a moving one that overtakes the player is passed");

        // a level kept as gzip may unpack to more than the 128 MB a level from the network may
        {
            fs::path const file = dir / "big.objects.jsonl";
            std::string const level =
                    "{\"meta\":true,\"levelID\":79,\"levelLength\":600}\n"
                    "{\"uid\":41,\"id\":1,\"type\":0,\"x\":300,\"y\":15,\"rx\":285,\"ry\":0,\"rw\":30,\"rh\":30}\n";
            std::ofstream(file, std::ios::binary) << gzipPadded(level, size_t{129} << 20);
            World w;
            std::string err;
            check(loadLevel(file.string(), w, &err) && std::any_of(w.objs.begin(), w.objs.end(), [](Obj const& o) { return o.uid == 41; }), ("gzip : a level of more than 128 MB unpacked loads " + err).c_str());
        }

        std::error_code ec;
        fs::remove_all(dir, ec);
        return check.failures;
    }

    // "apsim test": runs every self test on the handmade levels (synth, synthcore, synthmove, synthslope, synthw2, synthdeath, synthhuman,
    // syntharchive, synthswift, synthcampaign, synthrules); exits
    // with 1 when a check fails
    int cmdTest() {
        struct Suite {
            char const* name;
            int (*run)();
        };
        Suite const suites[] = {{"synth", [] { return cmdSynth(false); }},
                                {"synthcore", [] { return cmdSynthCore(); }},
                                {"synthmove", [] { return cmdSynthMove(); }},
                                {"synthslope", [] { return cmdSynthSlope(false); }},
                                {"synthw2", [] { return cmdSynthW2(); }},
                                {"synthdeath", [] { return cmdSynthDeath(); }},
                                {"synthhuman", [] { return cmdSynthHuman(); }},
                                {"syntharchive", [] { return cmdSynthArchive(); }},
                                {"synthswift", [] { return cmdSynthSwift(); }},
                                {"synthcampaign", [] { return cmdSynthCampaign(); }},
                                {"synthrules", [] { return cmdSynthRules(); }}};
        int failures = 0;
        for (auto const& suite : suites) {
            std::printf("== %s\n", suite.name);
            failures += suite.run();
        }
        std::printf("%s (%d failed check(s))\n", failures ? "test : FAILED" : "test : OK", failures);
        return failures ? 1 : 0;
    }
}

int main(int argc, char** argv) {
    bool const wantsHelp = argc >= 2 && (!std::strcmp(argv[1], "--help") || !std::strcmp(argv[1], "-h") || !std::strcmp(argv[1], "help"));
    if (argc < 2 || wantsHelp) {
        std::fprintf(wantsHelp ? stdout : stderr,
                     "usage: apsim test|verify|solve|campaign|replay|render|pathmap|snap|bench|synth ...\n"
                     "apsim <command> --help lists the options of a command.\n\n"
                     "replay, render, pathmap, snap: play a macro that needs a random seed\n"
                     "  --seed N                whole number from 0 to 4294967295\n"
                     "  --seed-mode tick|reset  tick (default): set before every tick, like a bot's constant seed; reset: set once after the level resets\n"
                     "solve --seed N is the seed before the level resets, campaign --seed N the seed of the search itself.\n");
        return wantsHelp ? 0 : 2;
    }
    if (argc == 3 && !std::strcmp(argv[2], "--help")) argc = 2;  // every command without arguments prints its usage
    ap::sim::g_rngLogFrom = ap::sim::debugOptions().rngLogFrom;
    ap::sim::g_rngLogTo = ap::sim::debugOptions().rngLogTo;
    if (!std::strcmp(argv[1], "verify")) return cmdVerify(argc, argv);
    if (!std::strcmp(argv[1], "info")) return cmdInfo(argc, argv);
    if (!std::strcmp(argv[1], "test")) return cmdTest();
    if (!std::strcmp(argv[1], "synth")) return cmdSynth(true) ? 1 : 0;
    if (!std::strcmp(argv[1], "bench")) return cmdBench(argc, argv);
    if (!std::strcmp(argv[1], "synthsearch")) return cmdSynthSearch(argc, argv);
    if (!std::strcmp(argv[1], "solve")) return cmdSolve(argc, argv);
    if (!std::strcmp(argv[1], "synthmove")) return cmdSynthMove() ? 1 : 0;
    if (!std::strcmp(argv[1], "synthcore")) return cmdSynthCore() ? 1 : 0;
    if (!std::strcmp(argv[1], "synthslope")) return cmdSynthSlope(true) ? 1 : 0;
    if (!std::strcmp(argv[1], "syntharchive")) return cmdSynthArchive() ? 1 : 0;
    if (!std::strcmp(argv[1], "replay")) return cmdReplay(argc, argv);
    if (!std::strcmp(argv[1], "render")) return cmdRender(argc, argv);
    if (!std::strcmp(argv[1], "snap")) return cmdSnap(argc, argv);
    if (!std::strcmp(argv[1], "pathmap")) return cmdPathMap(argc, argv);
    if (!std::strcmp(argv[1], "statediff")) return cmdStateDiff(argc, argv);
    if (!std::strcmp(argv[1], "robust")) return cmdRobust(argc, argv);
    if (!std::strcmp(argv[1], "synthcampaign")) return cmdSynthCampaign() ? 1 : 0;
    if (!std::strcmp(argv[1], "synthrules")) return cmdSynthRules() ? 1 : 0;
    if (!std::strcmp(argv[1], "campaign")) return cmdCampaign(argc, argv);
    if (!std::strcmp(argv[1], "xworld")) return cmdXWorld(argc, argv);
    std::fprintf(stderr, "unknown command\n");
    return 2;
}
