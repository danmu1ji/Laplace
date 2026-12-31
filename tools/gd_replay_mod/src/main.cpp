// Temporary standalone Geode mod: local.apt-replay
// Headless route replay in real Geometry Dash 2.2091.
// Reads a JSONL queue file, loads each level string, steps exact ticks at a route's TPS
// with scripted button bits, reports dead/complete per trial, and exits.
// Mod is inert unless APT_REPLAY_QUEUE is set.

#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <matjson.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <map>
#include <string>
#include <vector>

using namespace geode::prelude;

namespace replay_tps {

    constexpr double kVanillaTps = 240.0;
    constexpr double kTpsEpsilon = 1e-6;
    constexpr double kMinTps = 10.0;
    constexpr double kMaxTps = 10000.0;

    constexpr uintptr_t kStepCountPatchRva = 0x3408df;
    constexpr size_t kStepCountPatchLen = 0x42;

    constexpr std::array<uint8_t, kStepCountPatchLen> kVanillaStepBytes = {
        0xf3, 0x0f, 0x10, 0x86, 0x30, 0x03, 0x00, 0x00,
        0xf3, 0x44, 0x0f, 0x10, 0x15, 0x90, 0x47, 0x4f,
        0x00, 0xf3, 0x41, 0x0f, 0x5d, 0xc2, 0x0f, 0x5a,
        0xc0, 0x41, 0x0f, 0x28, 0xcf, 0xf2, 0x0f, 0x5e,
        0xc8, 0xf2, 0x0f, 0x59, 0x0d, 0xe8, 0x49, 0x4f,
        0x00, 0x0f, 0x57, 0xc0, 0xf2, 0x0f, 0x5a, 0xc1,
        0xff, 0x15, 0x73, 0xdb, 0x38, 0x00, 0x41, 0x0f,
        0x28, 0xca, 0xf3, 0x0f, 0x5f, 0xc8, 0xf3, 0x0f,
        0x2c, 0xf9,
    };

    std::mutex s_mx;
    bool s_initialized = false;
    std::atomic<bool> s_active{false};
    std::atomic<double> s_activeTps{kVanillaTps};
    std::atomic<bool> s_conflict{false};
    std::string s_conflictReason;
    alignas(4) std::atomic<uint32_t> s_expectedSteps{1};

    thread_local bool tl_drivingUpdate = false;
    thread_local int tl_drivingSteps = 1;
    thread_local double tl_drivingTps = kVanillaTps;

#ifdef GEODE_IS_WINDOWS
    Patch* s_patch = nullptr;

    double clampTps(double tps) {
        if (!std::isfinite(tps)) return kVanillaTps;
        return std::clamp(tps, kMinTps, kMaxTps);
    }

    uint8_t* patchAddress() {
        return reinterpret_cast<uint8_t*>(geode::base::get() + kStepCountPatchRva);
    }

    bool bytesMatchVanilla(uint8_t const* addr) {
        for (size_t i = 0; i < kStepCountPatchLen; ++i)
            if (addr[i] != kVanillaStepBytes[i]) return false;
        return true;
    }

    ByteVector buildPatchPayload() {
        ByteVector bytes(kStepCountPatchLen, 0x90);
        bytes[0] = 0x48;
        bytes[1] = 0xB8;
        uint64_t const ptr = reinterpret_cast<uint64_t>(&s_expectedSteps);
        std::memcpy(&bytes[2], &ptr, sizeof(ptr));
        bytes[10] = 0x8B;
        bytes[11] = 0x38;
        bytes[12] = 0xE9;
        int32_t const rel = static_cast<int32_t>(kStepCountPatchLen - 17);
        std::memcpy(&bytes[13], &rel, sizeof(rel));
        return bytes;
    }

    void sync(double targetTps, bool enabled) {
        std::lock_guard<std::mutex> lock(s_mx);
        double const tps = clampTps(targetTps);
        bool const want = enabled && std::abs(tps - kVanillaTps) >= kTpsEpsilon;
        if (!s_initialized) s_initialized = true;

        if (!want) {
            if (s_patch && s_patch->isEnabled()) s_patch->disable();
            s_active.store(false, std::memory_order_release);
            s_activeTps.store(kVanillaTps, std::memory_order_release);
            s_expectedSteps.store(1u, std::memory_order_relaxed);
            return;
        }
        if (s_patch && s_patch->isEnabled()) {
            s_activeTps.store(tps, std::memory_order_release);
            s_active.store(true, std::memory_order_release);
            return;
        }
        if (!bytesMatchVanilla(patchAddress())) {
            s_conflict.store(true, std::memory_order_release);
            s_conflictReason = "vanilla bytes modified at 0x3408df";
            s_active.store(false, std::memory_order_release);
            s_activeTps.store(kVanillaTps, std::memory_order_release);
            geode::log::error("replay tps bypass: conflict - {}", s_conflictReason);
            return;
        }
        if (!s_patch) {
            auto patch = Patch::create(patchAddress(), buildPatchPayload());
            if (!patch) {
                s_conflict.store(true, std::memory_order_release);
                s_conflictReason = "failed to create patch";
                return;
            }
            patch->setAutoEnable(false);
            auto claimed = Mod::get()->claimPatch(std::move(patch));
            if (!claimed) {
                s_conflict.store(true, std::memory_order_release);
                s_conflictReason = "failed to claim patch";
                return;
            }
            s_patch = claimed.unwrap();
        }
        auto res = s_patch->enable();
        if (!res) {
            s_conflict.store(true, std::memory_order_release);
            s_conflictReason = "patch enable failed";
            s_active.store(false, std::memory_order_release);
            return;
        }
        s_conflict.store(false, std::memory_order_release);
        s_expectedSteps.store(1u, std::memory_order_relaxed);
        s_activeTps.store(tps, std::memory_order_release);
        s_active.store(true, std::memory_order_release);
    }
#else
    void sync(double, bool) {}
#endif

    bool isActive() { return s_active.load(std::memory_order_acquire); }
    double activeTps() { return s_activeTps.load(std::memory_order_acquire); }
    bool conflictDetected() { return s_conflict.load(std::memory_order_acquire); }
    void setExpectedSteps(int steps) {
        s_expectedSteps.store(static_cast<uint32_t>(std::max(1, steps)), std::memory_order_relaxed);
    }
    bool consumeDrivenStep(int& outSteps, double& outTps) {
        if (!tl_drivingUpdate) return false;
        tl_drivingUpdate = false;
        outSteps = tl_drivingSteps;
        outTps = tl_drivingTps;
        return true;
    }

    class DrivenStepScope {
    public:
        DrivenStepScope(int steps, double tps) {
            if (!isActive()) return;
            m_engaged = true;
            m_prevActive = tl_drivingUpdate;
            m_prevSteps = tl_drivingSteps;
            m_prevTps = tl_drivingTps;
            tl_drivingUpdate = true;
            tl_drivingSteps = std::max(1, steps);
            tl_drivingTps = (std::isfinite(tps) && tps > 0.0) ? tps : activeTps();
            setExpectedSteps(tl_drivingSteps);
        }
        ~DrivenStepScope() {
            if (!m_engaged) return;
            tl_drivingUpdate = m_prevActive;
            tl_drivingSteps = m_prevSteps;
            tl_drivingTps = m_prevTps;
        }
    private:
        bool m_engaged = false;
        bool m_prevActive = false;
        int m_prevSteps = 1;
        double m_prevTps = 240.0;
    };
}

namespace {

    struct Trial {
        std::string name;
        int maxTicks = 60;
        double tps = 240.0;
        std::string p1Bits;
        std::string p2Bits;
        int logFrom = 0;
        int logTo = -1;
        bool downAt(std::string const& bits, int t) const {
            if (bits.empty() || t < 0) return false;
            if (t >= static_cast<int>(bits.size())) return false;
            return ((bits[static_cast<size_t>(t)] - '0') & 1) != 0;
        }
        // tick -> inputs queued inside it, in order: player ('1' or '2') then h or r
        std::map<int, std::string> swifts;
    };

    struct QueueItem {
        int levelId = 0;
        std::string name;
        std::string rawPath;
        int gameVersion = 22;
        bool twoPlayer = false;
        std::vector<Trial> trials;
    };

    void advanceActions(float dt) {
        struct Open : cocos2d::CCActionManager { using cocos2d::CCActionManager::update; };
        static_cast<Open*>(CCDirector::sharedDirector()->getActionManager())->update(dt);
    }

    struct ReplayState : public CCObject {
        std::filesystem::path queuePath;
        std::filesystem::path logPath;
        std::vector<QueueItem> queue;
        size_t nextIndex = 0;
        bool started = false;
        bool waitingForSetup = false;
        PlayLayer* pendingLayer = nullptr;
        bool stepping = false;
        bool allowUpdate = false;
        bool trialDied = false;
        bool trialComplete = false;
        int killerUid = 0;
        int killerId = 0;
        int killerType = 0;
        QueueItem activeItem;

        static ReplayState* get() {
            static ReplayState* inst = new ReplayState();
            return inst;
        }

        void appendLog(matjson::Value const& obj) {
            std::error_code ec;
            std::filesystem::create_directories(logPath.parent_path(), ec);
            std::ofstream out(logPath, std::ios::out | std::ios::app);
            if (out.is_open()) {
                out << obj.dump(matjson::NO_INDENTATION) << "\n";
                out.flush();
            }
        }

        static std::string readFileTrim(std::string const& path) {
            std::ifstream in(std::filesystem::path(path), std::ios::binary);
            if (!in.is_open()) return {};
            std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
            return s;
        }

        void loadQueue() {
            queue.clear();
            std::ifstream in(queuePath);
            std::string line;
            while (std::getline(in, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
                if (line.empty()) continue;
                auto p = matjson::parse(line);
                if (!p.isOk()) continue;
                auto const& v = p.unwrap();
                QueueItem it;
                it.levelId = static_cast<int>(v["level_id"].asInt().unwrapOr(0));
                it.name = v["name"].asString().unwrapOr("lvl");
                it.rawPath = v["raw_path"].asString().unwrapOr("");
                it.gameVersion = static_cast<int>(v["game_version"].asInt().unwrapOr(22));
                it.twoPlayer = v["two_player"].asBool().unwrapOr(false);
                double const itemTps = v["tps"].asDouble().unwrapOr(240.0);
                if (v["trials"].isArray()) {
                    for (auto const& tv : v["trials"].asArray().unwrap()) {
                        Trial tr;
                        tr.name = tv["name"].asString().unwrapOr("t");
                        tr.maxTicks = static_cast<int>(tv["max_ticks"].asInt().unwrapOr(60));
                        tr.tps = tv["tps"].asDouble().unwrapOr(itemTps);
                        if (!(tr.tps > 0.0) || !std::isfinite(tr.tps)) tr.tps = 240.0;
                        tr.p1Bits = tv["p1"].asString().unwrapOr("");
                        if (auto const* sws = tv.contains("sw") && tv["sw"].isArray() ? &tv["sw"] : nullptr)
                            for (size_t k = 0; k < sws->size(); ++k)
                                tr.swifts[static_cast<int>((*sws)[k][0].asInt().unwrapOr(-1))] =
                                        (*sws)[k][1].asString().unwrapOr("");
                        tr.p2Bits = tv["p2"].asString().unwrapOr("");
                        tr.logFrom = static_cast<int>(tv["log_from"].asInt().unwrapOr(0));
                        tr.logTo = static_cast<int>(tv["log_to"].asInt().unwrapOr(-1));
                        it.trials.push_back(std::move(tr));
                    }
                }
                if (it.levelId > 0 && !it.rawPath.empty()) queue.push_back(std::move(it));
            }
        }

        void finish(char const* reason) {
            appendLog(matjson::makeObject({{"ev", "done"}, {"reason", std::string(reason)}, {"conflict", replay_tps::conflictDetected()}}));
            std::fflush(nullptr);
            std::_Exit(0);
        }

        void stepNext(float) {
            if (waitingForSetup) return;
            if (nextIndex >= queue.size()) {
                finish("complete");
                return;
            }
            activeItem = queue[nextIndex++];
            std::string raw = readFileTrim(activeItem.rawPath);
            if (raw.empty()) {
                appendLog(matjson::makeObject({{"ev", "error"}, {"level_id", activeItem.levelId}, {"err", "missing_raw"}}));
                stepNext(0.f);
                return;
            }
            if (auto* fmod = FMODAudioEngine::sharedEngine()) {
                fmod->stopAllMusic(true);
                fmod->stopAllEffects();
                fmod->m_musicVolume = 0.f;
                fmod->m_sfxVolume = 0.f;
            }
            auto* level = GJGameLevel::create();
            level->m_levelID = activeItem.levelId;
            level->m_levelName = activeItem.name;
            level->m_levelString = raw;
            level->m_gameVersion = activeItem.gameVersion;
            level->m_twoPlayerMode = activeItem.twoPlayer;
            level->m_levelType = GJLevelType::Saved;
            level->m_lowDetailModeToggled = false;
            level->m_isEditable = false;
            waitingForSetup = true;
            auto* scene = PlayLayer::scene(level, false);
            if (!scene) {
                waitingForSetup = false;
                appendLog(matjson::makeObject({{"ev", "error"}, {"level_id", activeItem.levelId}, {"err", "null_scene"}}));
                stepNext(0.f);
                return;
            }
            CCDirector::sharedDirector()->replaceScene(scene);
        }

        void runTrialsScheduled(float) {
            if (!pendingLayer) return;
            PlayLayer* pl = pendingLayer;
            pendingLayer = nullptr;
            runTrials(pl);
        }

        void runTrials(PlayLayer* pl) {
            stepping = true;
            allowUpdate = false;
            pl->m_player1->m_isLocked = false;
            if (pl->m_player2) pl->m_player2->m_isLocked = false;

            appendLog(matjson::makeObject({
                {"ev", "level_start"},
                {"level_id", activeItem.levelId},
                {"name", activeItem.name},
                {"twoPlayer", pl->m_level->m_twoPlayerMode},
                {"trials", static_cast<int>(activeItem.trials.size())},
            }));

            for (auto const& tr : activeItem.trials) {
                // buttons held or queued by the previous trial must not reach this one
                auto releaseInputs = [pl]() {
                    pl->handleButton(false, 1, true);
                    pl->handleButton(false, 1, false);
                    pl->m_queuedButtons.clear();
                };
                releaseInputs();
                // a death reset or end animation left by the previous trial must not fire in this one
                CCDirector::sharedDirector()->getActionManager()->removeAllActions();
                replay_tps::sync(tr.tps, true);
                // at a non-240 rate without the step patch the game runs the wrong physics step
                bool const tpsOk = std::abs(tr.tps - replay_tps::kVanillaTps) < replay_tps::kTpsEpsilon ||
                                   replay_tps::isActive();
                pl->resetLevel();
                if (!pl->m_started) pl->startGame();
                releaseInputs();
                pl->m_started = true;
                pl->m_isPracticeMode = false;
                pl->m_player1->m_isLocked = false;
                pl->m_player1->m_isDead = false;
                if (pl->m_player2) {
                    pl->m_player2->m_isLocked = false;
                    pl->m_player2->m_isDead = false;
                }
                if (auto* fmod = FMODAudioEngine::sharedEngine()) {
                    fmod->stopAllMusic(true);
                    fmod->stopAllEffects();
                }
                pl->m_extraDelta = 0.0;
                pl->m_resumeTimer = 0;
                trialDied = false;
                trialComplete = false;
                bool const hadEndChecked = pl->m_endChecked;
                killerUid = 0;
                killerId = 0;
                killerType = 0;
                bool prevP1 = false;
                bool prevP2 = false;
                auto jumpDump = [pl, &tr](char const* what, int t, double before, double after) {
                    static FILE* jf = []() -> FILE* {
                        char const* p = std::getenv("APT_JUMP_FILE");
                        return p ? std::fopen(p, "w") : nullptr;
                    }();
                    if (!jf) return;
                    auto* p1p = pl->m_player1;
                    std::fprintf(jf, "jump %s trial=%s t=%d before=%.6f after=%.6f x=%.4f y=%.4f md=%d mini=%.2f\n",
                                 what, tr.name.c_str(), t, before, after,
                                 p1p ? static_cast<double>(p1p->m_position.x) : 0.0,
                                 p1p ? static_cast<double>(p1p->m_position.y) : 0.0,
                                 p1p ? ((p1p->m_isDart ? 1 : 0) | (p1p->m_isShip ? 2 : 0) | (p1p->m_isBall ? 4 : 0) |
                                        (p1p->m_isSwing ? 8 : 0) | (p1p->m_isBird ? 16 : 0) | (p1p->m_isRobot ? 32 : 0) |
                                        (p1p->m_isSpider ? 64 : 0)) : 0,
                                 p1p ? static_cast<double>(p1p->m_vehicleSize) : 0.0);
                    std::fflush(jf);
                };
                std::pair<int, int> jumpWin = []() {
                    char const* f = std::getenv("APT_JUMP_FROM");
                    char const* t = std::getenv("APT_JUMP_TO");
                    return std::pair<int, int>{f ? std::atoi(f) : 0, t ? std::atoi(t) : 0};
                }();
                bool const jumpLog = std::getenv("APT_DUMP_JUMP") != nullptr;
                int endTick = 0;
                bool died = false;
                bool completed = false;

                for (int t = 0; t < tr.maxTicks; ++t) {
                    bool p1 = tr.downAt(tr.p1Bits, t);
                    bool p2 = tr.downAt(tr.p2Bits, t);
                    pl->m_extraDelta = 0.0;
                    pl->m_resumeTimer = 0;
                    // Queued, like real input and our mod: GD applies it inside update(), after
                    // this step's portals. handleButton() here would apply it before them.
                    bool const pressed = p1 && !prevP1;
                    double const yvBefore = pl->m_player1 ? pl->m_player1->m_yVelocity : 0.0;
                    if (auto it = tr.swifts.find(t); it != tr.swifts.end())
                        for (size_t k = 0; k + 1 < it->second.size(); k += 2) {
                            bool const second = it->second[k] == '2';
                            bool const down = it->second[k + 1] == 'h';
                            pl->queueButton(1, down, second, 0.0);
                            (second ? prevP2 : prevP1) = down;
                        }
                    if (p1 != prevP1) {
                        pl->queueButton(1, p1, false, 0.0);
                        prevP1 = p1;
                    }
                    if (p2 != prevP2) {
                        pl->queueButton(1, p2, true, 0.0);
                        prevP2 = p2;
                    }
                    float timeWarp = pl->m_gameState.m_timeWarp;
                    if (!(timeWarp > 0.f) || timeWarp > 1.f) timeWarp = 1.f;
                    float const dt = static_cast<float>(static_cast<double>(timeWarp) / tr.tps);

                    allowUpdate = true;
                    {
                        replay_tps::DrivenStepScope const scope(1, tr.tps);
                        pl->PlayLayer::update(dt);
                    }
                    allowUpdate = false;
                    // Real play advances cocos actions between frames and this loop has no frames.
                    // The dash spin is one: without it stopDashing() leaves the player unrotated.
                    advanceActions(dt);
                    endTick = t + 1;
                    // "after" is the tick-end velocity, the same point the simulator's trace reports
                    if (pressed && jumpLog) {
                        jumpDump("press", t, yvBefore, pl->m_player1 ? pl->m_player1->m_yVelocity : 0.0);
                    }
                    if (jumpLog && t >= jumpWin.first && t <= jumpWin.second) {
                        jumpDump("update", t, 0.0, pl->m_player1 ? pl->m_player1->m_yVelocity : 0.0);
                    }

                    if (char const* dumpId = std::getenv("APT_DUMP_OBJ")) {
                        static int const dumpFrom = []() {
                            char const* e = std::getenv("APT_DUMP_FROM");
                            return e ? std::atoi(e) : 0;
                        }();
                        static int const dumpTo = []() {
                            char const* e = std::getenv("APT_DUMP_TO");
                            return e ? std::atoi(e) : 0;
                        }();
                        int const wantId = std::atoi(dumpId);
                        static FILE* dumpFile = []() -> FILE* {
                            char const* f = std::getenv("APT_DUMP_FILE");
                            return f ? std::fopen(f, "a") : nullptr;
                        }();
                        auto dump = [&](char const* fmt, auto... args) {
                            if (dumpFile) {
                                std::fprintf(dumpFile, fmt, args...);
                                std::fflush(dumpFile);
                            }
                        };
                        if (t >= dumpFrom && t <= dumpTo) {
                            auto* p = pl->m_player1;
                            auto const pr = p->getObjectRect();
                            dump(
                                "[gdpl] t=%d x=%.4f y=%.4f rect=[%.4f,%.4f,%.4f,%.4f] rot=%.2f md=%d mini=%.2f ud=%d\n", t,
                                p->m_position.x, p->m_position.y, pr.origin.x, pr.origin.y, pr.size.width, pr.size.height,
                                p->getRotation(),
                                (p->m_isDart ? 1 : 0) | (p->m_isShip ? 2 : 0) | (p->m_isBall ? 4 : 0) |
                                    (p->m_isSwing ? 8 : 0) | (p->m_isBird ? 16 : 0) | (p->m_isRobot ? 32 : 0) |
                                    (p->m_isSpider ? 64 : 0),
                                p->m_vehicleSize, p->m_isUpsideDown ? 1 : 0);
                            if (pl->m_objects) {
                                for (unsigned i = 0; i < pl->m_objects->count(); ++i) {
                                    auto* obj = static_cast<GameObject*>(pl->m_objects->objectAtIndex(i));
                                    if (!obj || obj->m_objectID != wantId) continue;
                                    auto const r = obj->getObjectRect();
                                    if (std::abs(r.getMidX() - p->m_position.x) > 90.f) continue;
                                    if (std::abs(r.getMidY() - p->m_position.y) > 90.f) continue;
                                    dump(
                                        "[gdobj] t=%d uid=%d id=%d pos=(%.4f,%.4f) rot=%.2f rect=[%.4f,%.4f,%.4f,%.4f] "
                                        "act=%d\n",
                                        t, obj->m_uniqueID, obj->m_objectID, obj->getPositionX(), obj->getPositionY(),
                                        obj->getRotation(), r.origin.x, r.origin.y, r.size.width, r.size.height,
                                        obj->m_isActivated ? 1 : 0);
                                }
                            }
                        }
                    }

                    auto* pl1 = pl->m_player1;
                    if (pl->m_endChecked && !hadEndChecked) trialComplete = true;
                    died = trialDied || pl1->m_isDead;
                    completed = trialComplete;
                    bool logThis = (tr.logTo >= tr.logFrom && tr.logTo >= 0 && t >= tr.logFrom && t <= tr.logTo) ||
                                   died || completed || t == 0 || t == tr.maxTicks - 1;
                    if (logThis) {
                        appendLog(matjson::makeObject({
                            {"ev", "tick"},
                            {"level_id", activeItem.levelId},
                            {"trial", tr.name},
                            {"t", t},
                            {"tps", tr.tps},
                            {"b1", p1 ? 1 : 0},
                            {"x", static_cast<double>(pl1->m_position.x)},
                            {"y", static_cast<double>(pl1->m_position.y)},
                            {"yv", pl1->m_yVelocity},
                            {"rot", static_cast<double>(pl1->getRotation())},
                            {"ud", pl1->m_isUpsideDown ? 1 : 0},
                            {"md", (pl1->m_isDart ? 1 : 0) | (pl1->m_isShip ? 2 : 0) | (pl1->m_isBall ? 4 : 0) |
                                           (pl1->m_isSwing ? 8 : 0) | (pl1->m_isBird ? 16 : 0) |
                                           (pl1->m_isRobot ? 32 : 0) | (pl1->m_isSpider ? 64 : 0)},
                            {"mini", pl1->m_vehicleSize < 1.0 ? 1 : 0},
                            {"dead", died ? 1 : 0},
                            {"complete", completed ? 1 : 0},
                            {"killerUid", killerUid},
                            {"killerId", killerId},
                            {"levelLength", pl->m_level ? pl->m_level->m_levelLength : -1},
                            {"endX", static_cast<double>(pl->m_endXPosition)},
                            {"endChecked", pl->m_endChecked ? 1 : 0},
                            {"endPosX", static_cast<double>(pl->m_endPosition.x)},
                            {"paused", pl->m_isPaused ? 1 : 0},
                            {"locked", pl1->m_isLocked ? 1 : 0},
                        }));
                    }
                    if (died || completed) break;
                }
                appendLog(matjson::makeObject({
                    {"ev", "trial_end"},
                    {"level_id", activeItem.levelId},
                    {"name", activeItem.name},
                    {"trial", tr.name},
                    {"tps", tr.tps},
                    {"tps_ok", tpsOk},
                    {"requested_ticks", tr.maxTicks},
                    {"ticks", endTick},
                    {"dead", died ? 1 : 0},
                    {"complete", completed ? 1 : 0},
                    {"killerUid", killerUid},
                    {"killerId", killerId},
                    {"x", static_cast<double>(pl->m_player1->m_position.x)},
                    {"y", static_cast<double>(pl->m_player1->m_position.y)},
                }));
            }

            replay_tps::sync(240.0, false);
            stepping = false;
            allowUpdate = false;
            if (auto* fmod = FMODAudioEngine::sharedEngine()) {
                fmod->stopAllMusic(true);
                fmod->stopAllEffects();
            }
            CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                schedule_selector(ReplayState::leaveScene), this, 0.f, 0, 0.05f, false
            );
        }

        void leaveScene(float) {
            CCDirector::sharedDirector()->replaceScene(CCScene::create());
            CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                schedule_selector(ReplayState::stepNext), this, 0.f, 0, 0.10f, false
            );
        }
    };

} // namespace

class $modify(ReplayMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        auto& st = *ReplayState::get();
        if (!st.started) {
            char const* q = std::getenv("APT_REPLAY_QUEUE");
            char const* l = std::getenv("APT_REPLAY_LOG");
            if (!q || !*q || !l || !*l) return true;
            st.started = true;
            st.queuePath = q;
            st.logPath = l;
            st.loadQueue();
            if (st.queue.empty()) {
                st.finish("empty_queue");
            } else {
                CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                    schedule_selector(ReplayState::stepNext), &st, 0.f, 0, 0.5f, false
                );
            }
        }
        return true;
    }
};

class $modify(ReplayPlayLayer, PlayLayer) {
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        auto& st = *ReplayState::get();
        if (st.waitingForSetup) {
            st.waitingForSetup = false;
            st.pendingLayer = this;
            CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                schedule_selector(ReplayState::runTrialsScheduled), &st, 0.f, 0, 0.05f, false
            );
        }
    }
    void destroyPlayer(PlayerObject* player, GameObject* object) {
        auto& st = *ReplayState::get();
        if (st.stepping && object != m_anticheatSpike && !st.trialDied) {
            st.trialDied = true;
            if (object) {
                st.killerUid = object->m_uniqueID;
                st.killerId = object->m_objectID;
                st.killerType = static_cast<int>(object->m_objectType);
            }
        }
        PlayLayer::destroyPlayer(player, object);
    }
    void levelComplete() {
        auto& st = *ReplayState::get();
        if (st.stepping) {
            st.trialComplete = true;
            return;
        }
        PlayLayer::levelComplete();
    }
    void updateProgressbar() {
        auto& st = *ReplayState::get();
        if (st.stepping && replay_tps::isActive() && m_level && m_level->m_timestamp > 0) {
            unsigned int const oldProgress = m_gameState.m_currentProgress;
            m_gameState.m_currentProgress = static_cast<unsigned int>(std::max<long long>(0, std::llround(m_gameState.m_levelTime * 480.0)));
            PlayLayer::updateProgressbar();
            m_gameState.m_currentProgress = oldProgress;
            return;
        }
        PlayLayer::updateProgressbar();
    }
};

class $modify(ReplayGJBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::getModifiedDelta", geode::Priority::VeryEarly);
    }

    double getModifiedDelta(float dt) {
        if (!replay_tps::isActive()) {
            double r = GJBaseGameLayer::getModifiedDelta(dt);
            return r;
        }

        bool const resuming = m_resumeTimer > 0;
        if (resuming) {
            --m_resumeTimer;
            dt = 0.f;
        }

        int drivenSteps = 0;
        double drivenTps = 240.0;
        if (replay_tps::consumeDrivenStep(drivenSteps, drivenTps)) {
            if (resuming) {
                replay_tps::setExpectedSteps(1);
                return 0.0;
            }
            double tw = static_cast<double>(m_gameState.m_timeWarp);
            if (!(tw > 0.0) || tw > 1.0) tw = 1.0;
            m_extraDelta = 0.0;
            replay_tps::setExpectedSteps(std::max(1, drivenSteps));
            return static_cast<double>(drivenSteps) * (tw / drivenTps);
        }

        double const tps = replay_tps::activeTps();
        double tw = static_cast<double>(m_gameState.m_timeWarp);
        if (!(tw > 0.0) || tw > 1.0) tw = 1.0;
        double const spt = tw / tps;
        double const totalDelta = static_cast<double>(dt) + m_extraDelta;
        long long rawSteps = std::llround(totalDelta / spt);
        if (rawSteps < 0) rawSteps = 0;
        int const steps = static_cast<int>(std::min<long long>(rawSteps, std::numeric_limits<int>::max() / 2));
        double const newDelta = static_cast<double>(steps) * spt;
        m_extraDelta = totalDelta - newDelta;
        replay_tps::setExpectedSteps(std::max(1, steps));
        return newDelta;
    }

    void update(float dt) {
        auto& st = *ReplayState::get();
        if (st.stepping && !st.allowUpdate) return;
        GJBaseGameLayer::update(dt);
    }
};
