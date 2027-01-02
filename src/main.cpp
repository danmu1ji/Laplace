// Geode hooks on PlayLayer, GJBaseGameLayer, the keyboard and the effect manager: plugs the mod into the game loop,
// resets, deaths, inputs and keys, and decides how many physics steps the game plays per frame.

#include "log.hpp"
#include "engine.hpp"
#include "long_search.hpp"
#include "macro.hpp"
#include "ghosts.hpp"
#include "overlay.hpp"
#include "path_check.hpp"
#include "platform/platform.hpp"
#include "recorder.hpp"
#include "settings.hpp"
#include "simplanner.hpp"
#include "tps_bypass.hpp"
#include "world_export.hpp"
#include "actions.hpp"
#include "editor.hpp"
#include "input_recorder.hpp"
#include "ui/menu.hpp"

#include <Geode/Geode.hpp>
#include <bit>
#include <cmath>
#include <limits>
#include <chrono>
#include <Geode/modify/CCKeyboardDispatcher.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/EnhancedGameObject.hpp>
#include <Geode/modify/FMODAudioEngine.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJEffectManager.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/modify/UILayer.hpp>

#include <algorithm>
#include "paths.hpp"

using namespace geode::prelude;
using ap::Engine;
using ap::SimPlanner;

namespace {
    std::vector<geode::Ref<CCNode>> s_pausedNodes;

    StartPosObject* g_worldStartPos = nullptr;

    // adds node and all its children to out
    void collectNodes(CCNode* node, std::vector<geode::Ref<CCNode>>& out) {
        if (!node) return;
        out.emplace_back(node);
        if (auto* children = node->getChildren())
            for (auto* child : CCArrayExt<CCNode*>(children)) collectNodes(child, out);
    }

    // pauses both players' cocos actions so the dash rotation doesn't run on real time during a freeze
    void pausePlayerActions(PlayLayer* pl) {
        if (!s_pausedNodes.empty() || !pl) return;
        collectNodes(pl->m_player1, s_pausedNodes);
        collectNodes(pl->m_player2, s_pausedNodes);
        auto* actionManager = CCDirector::sharedDirector()->getActionManager();
        for (auto& node : s_pausedNodes) actionManager->pauseTarget(node.data());
    }

    // resumes the actions paused by pausePlayerActions
    void resumePlayerActions() {
        if (s_pausedNodes.empty()) return;
        auto* actionManager = CCDirector::sharedDirector()->getActionManager();
        for (auto& node : s_pausedNodes) actionManager->resumeTarget(node.data());
        s_pausedNodes.clear();
    }

    std::vector<GameObject*> s_tfCand;
    PlayLayer* s_tfLayer = nullptr;

    // true if the object matters for gameplay (not decoration, not a trigger)
    bool gameplayObject(GameObject* obj) {
        if (!obj) return false;
        int const type = static_cast<int>(obj->m_objectType);
        return type != static_cast<int>(GameObjectType::Decoration) &&
                type != static_cast<int>(GameObjectType::Modifier);
    }

    // fills s_tfCand once the level is loaded
    void collectTransformCandidates(PlayLayer* pl) {
        s_tfCand.clear();
        s_tfLayer = pl;
        if (!pl || !pl->m_objects) return;
        for (auto* obj : CCArrayExt<GameObject*>(pl->m_objects))
            if (gameplayObject(obj) && obj->m_groups && obj->m_groupCount > 0) s_tfCand.push_back(obj);
    }

    // copies scale and rotation to the nodes of gameplay objects after every step
    void resyncGameplayObjects(GJBaseGameLayer* layer) {
        // objects moved by area triggers this step; the game itself copies them to their nodes on the visible frame only
        auto const& areaObjects = layer->m_processedAreaObjects;
        int const count = std::min(layer->m_processedAreaObjectsCount, static_cast<int>(areaObjects.size()));
        for (int i = 0; i < count; ++i) {
            if (GameObject* obj = areaObjects[static_cast<size_t>(i)]; gameplayObject(obj)) {
                obj->setRRotation(0.f);
                obj->setRScale(1.f);
            }
        }
        if (!s_tfLayer || static_cast<GJBaseGameLayer*>(s_tfLayer) != layer) return;
        int const commandIndex = static_cast<int>(layer->m_gameState.m_commandIndex);
        for (GameObject* obj : s_tfCand) {
            // m_unk4CC: command index of the last transform trigger applied to the object
            if (obj->m_unk4CC == commandIndex) obj->setRScale(1.f);
        }
    }

    // updates the status line and the drawn path, called every frame
    void refreshUi(PlayLayer* pl) {
        auto& planner = SimPlanner::get();
        auto& engine = Engine::get();
        auto const& settings = ap::Settings::get();
        auto const phase = planner.phase();
        bool const playing = engine.playing();
        bool const recording = ap::Recorder::get().enabled();
        bool const longRunning = ap::LongSearch::get().running();

        struct StatusKey {
            PlayLayer* layer = nullptr;
            SimPlanner::Phase phase = SimPlanner::Phase::Idle;
            bool playing = false;
            bool recording = false;
            bool longRunning = false;
            size_t playInputs = 0;
            bool operator==(StatusKey const&) const = default;
        };
        static StatusKey lastKey{};
        static auto lastStatus = std::chrono::steady_clock::time_point{};
        StatusKey const key{pl, phase, playing, recording, longRunning, playing ? engine.playMacroInputs() : 0u};
        auto const now = std::chrono::steady_clock::now();
        if (key != lastKey || now - lastStatus >= std::chrono::milliseconds(100)) {
            lastKey = key;
            lastStatus = now;
            auto withRecording = [recording](std::string text) {
                if (recording) text += " (debug recording)";
                return text;
            };
            if (phase == SimPlanner::Phase::Live || phase == SimPlanner::Phase::OfflineSearch) {
                ap::Overlay::setStatus(withRecording(planner.statusText()));
            } else if (playing) {
                ap::Overlay::setStatus(withRecording(fmt::format(
                        "Laplace: playing the macro ({} inputs) - {} to stop", key.playInputs, ap::stopName(ap::Action::Play))));
            } else if (phase == SimPlanner::Phase::OfflineDone || phase == SimPlanner::Phase::OfflineFailed) {
                ap::Overlay::setStatus(withRecording(planner.statusText()));
            } else {
                std::string text = ap::Recorder::get().statusText();
                if (text.empty() && longRunning) text = ap::LongSearch::get().shortStatus();
                ap::Overlay::setStatus(text);
            }
        }

        static size_t checkedInputs = 0;
        static ap::secret_report::Ghosts ghosts;
        static bool wasPlaying = false;
        // comparing the clicks is for when a macro starts, and now and then for ways that are found while it plays
        static int untilCheck = 0;
        if (!playing || !settings.findSecretWays) ghosts = nullptr;
        else if (!wasPlaying || checkedInputs != engine.playMacroInputs() || (!ghosts && --untilCheck <= 0)) {
            ghosts = ap::secret_report::ghostsFor(engine.playbackMacro());
            checkedInputs = engine.playMacroInputs();
            untilCheck = 60;
        }
        wasPlaying = playing && settings.findSecretWays;
        ap::GhostView::show(pl, engine.inSetup() ? nullptr : ghosts, engine.curStep() - 1);

        if (phase == SimPlanner::Phase::Live) {
            static PlayLayer* lastPathLayer = nullptr;
            static unsigned lastVersion = ~0u;
            static int lastBucket = -1;
            static auto lastDraw = std::chrono::steady_clock::time_point{};
            if (lastPathLayer != pl) {
                lastPathLayer = pl;
                lastVersion = ~0u;
                lastBucket = -1;
            }
            if (settings.overlay) {
                int const liveStep = planner.liveStep();
                double const tps = std::max(1.0, planner.runTps());
                int const bucketTicks = std::max(1, static_cast<int>(std::llround(tps)));
                int const bucket = liveStep / bucketTicks;
                unsigned const version = planner.pathVersion();
                bool const cameraMoved = ap::Overlay::pointsNeedRedraw();
                if (cameraMoved ||
                    ((version != lastVersion || bucket != lastBucket) &&
                     (bucket != lastBucket || now - lastDraw > std::chrono::milliseconds(200)))) {
                    lastVersion = version;
                    lastBucket = bucket;
                    lastDraw = now;
                    int const from = std::max(0, bucket * bucketTicks - bucketTicks);
                    int const windowTicks = std::max(1, static_cast<int>(std::llround(tps * 15.0)));
                    // 120 points per second of level at every TPS
                    int const stride = std::max(1, static_cast<int>(std::llround(tps / 120.0)));
                    ap::Overlay::drawPoints(planner.plannedPath(from, from + windowTicks, stride), from);
                }
            } else {
                ap::Overlay::clearPath();
                lastBucket = -1;  // drawn at once when it is turned on again
            }
            return;
        }

        ap::sim::RoutePoints route;
        // a solved route is drawn while it plays, a search's best while it runs or after it failed
        if (settings.overlay && (playing || phase == SimPlanner::Phase::OfflineSearch ||
                                 phase == SimPlanner::Phase::OfflineFailed))
            route = planner.routePoints();
        if (settings.overlay && !route && !playing && longRunning) route = ap::LongSearch::get().routePoints(pl);
        ap::Overlay::drawRoute(route);
    }

    //starts or stops the search, live or offline
    void toggleSolve(bool live) {
        auto* pl = PlayLayer::get();
        if (!pl) return;
        auto& planner = SimPlanner::get();
        if (planner.running()) {
            planner.stop();
            Notification::create("Laplace: stopped", NotificationIcon::Info)->show();
            return;
        }
        if (Engine::get().playing()) Engine::get().stopPlayback();
        if (pl->m_isPlatformer) {
            Notification::create("Laplace: platformer levels are not supported", NotificationIcon::Error)->show();
            return;
        }
        if (!planner.hasWorld()) {
            Notification::create("Laplace: this level could not be loaded into the simulator", NotificationIcon::Error)->show();
            return;
        }
        if (ap::LongSearch::get().running()) {
            ap::LongSearch::get().stop();
            Notification::create("Laplace: long search stopped and saved", NotificationIcon::Info)->show();
        }
        bool started = live ? planner.startLive(pl) : planner.startOffline(pl);
        if (!started) Notification::create("Laplace: cannot start here", NotificationIcon::Error)->show();
    }

    // starts or stops playing the last macro found
    void togglePlay() {
        auto* pl = PlayLayer::get();
        if (!pl) return;
        auto& engine = Engine::get();
        if (SimPlanner::get().running()) return;
        if (engine.playing()) {
            engine.stopPlayback();
            Notification::create("Laplace: playback stopped", NotificationIcon::Info)->show();
            return;
        }
        auto const& macro = SimPlanner::get().macro();
        if (macro.empty()) {
            Notification::create(
                    fmt::format("Laplace: no macro to play yet (run the bot first with {} or {})", ap::keyName(ap::Action::Offline), ap::keyName(ap::Action::Live)), NotificationIcon::Warning)->show();
            return;
        }
        engine.startPlayback(macro);
    }

    // writes the last macro found as a .gdr file in the mod save folder
    void exportMacro() {
        auto* pl = PlayLayer::get();
        auto const& macro = SimPlanner::get().macro();
        if (!pl || macro.empty()) {
            Notification::create("Laplace: no macro to export", NotificationIcon::Warning)->show();
            return;
        }
        std::string levelName = pl->m_level ? std::string(pl->m_level->m_levelName) : "level";
        int levelId = pl->m_level ? static_cast<int>(pl->m_level->m_levelID.value()) : 0;
        auto result = macro.exportGDR(ap::saveDir() / "macros", levelName, levelId, Mod::get()->getVersion().toVString());
        if (result) {
            ap::Log::printf("macro exported: {}", ap::pathText(result.unwrap()));
            Notification::create("Laplace: macro exported (mod save folder, macros/)", NotificationIcon::Success)
                    ->show();
        } else {
            Notification::create(fmt::format("Laplace: export failed: {}", result.unwrapErr()), NotificationIcon::Error)->show();
        }
    }
}

namespace {
    struct SafeState {
        PlayLayer* layer = nullptr;
        bool botTouched = false;
        bool snap = false;
        int jumpsStat = 0;
        int levelJumps = 0;
    };
    SafeState g_safe;

    // true if the bot is controlling the game right now
    bool botControls() {
        auto& engine = Engine::get();
        return engine.playing() || engine.active() || SimPlanner::get().phase() == SimPlanner::Phase::Live;
    }

    // saves the jump counters (stat "1" and level jumps) to restore them later
    void safeSnapshot(PlayLayer* pl) {
        g_safe.snap = true;
        g_safe.jumpsStat = GameStatsManager::sharedState()->getStat("1");
        g_safe.levelJumps = pl->m_level ? static_cast<int>(pl->m_level->m_jumps.value()) : 0;
    }

    // marks the attempt as touched once the bot takes control
    void safeObserve(PlayLayer* pl) {
        if (g_safe.layer != pl) g_safe = SafeState{pl};
        if (botControls()) {
            if (!g_safe.botTouched && !g_safe.snap) safeSnapshot(pl);
            g_safe.botTouched = true;
        }
    }

    // returns true if safe mode must stop this attempt from counting
    bool safeBlocks(PlayLayer* pl) {
        safeObserve(pl);
        return ap::Settings::get().safeMode && g_safe.botTouched;
    }

    // puts the jump counters back to their saved values
    void safeRestoreJumps(PlayLayer* pl) {
        if (!safeBlocks(pl) || !g_safe.snap) return;
        GameStatsManager::sharedState()->setStat("1", g_safe.jumpsStat);
        if (pl->m_level) pl->m_level->m_jumps = g_safe.levelJumps;
    }

    // new attempt (right after resetLevel), played by the bot or not
    void safeNewAttempt(PlayLayer* pl, bool controlled) {
        g_safe = SafeState{pl};
        if (controlled) {
            g_safe.botTouched = true;
            safeSnapshot(pl);
        }
    }
}

namespace {
    struct DashArt {
        PlayerObject* p = nullptr;
        int step = 0;
        float sign = 1.f;
    };
    DashArt s_dashArt[2];

    PlayLayer* g_activeLayer = nullptr;
    double g_cadenceAcc = 0.0;
    PlayLayer* g_cadenceLayer = nullptr;

    // stops searches and drops every pointer to the closing level; safe to call more than once
    void leaveLevel(PlayLayer* pl, bool restoreJumps) {
        if (!g_activeLayer) return;
        if (pl && g_activeLayer != pl) return;
        PlayLayer* const leaving = g_activeLayer;
        g_activeLayer = nullptr;
        if (restoreJumps) safeRestoreJumps(leaving);
        g_safe = SafeState{};
        g_worldStartPos = nullptr;
        s_dashArt[0] = DashArt{};
        s_dashArt[1] = DashArt{};
        g_cadenceLayer = nullptr;
        g_cadenceAcc = 0.0;
        ap::forgetAreaRandom();
        resumePlayerActions();
        s_tfCand.clear();
        s_tfLayer = nullptr;
        SimPlanner::get().onLayerGone();
        ap::Recorder::get().onLayerGone();
        ap::PathCheck::get().onLayerGone();
        ap::Editor::get().onLayerGone();
        ap::InputRecorder::get().onLayerGone();
        Engine::get().onLayerGone();
        ap::Overlay::detach();
        ap::GhostView::detach();
    }

    // the engine cuts the completion of a played macro off, so the check ends before that
    void finishPlaybackCheck() {
        if (Engine::get().playing() && !Engine::get().active()) ap::PathCheck::get().finish("level complete");
    }
}

class $modify(APPlayLayer, PlayLayer){
struct Fields {
    PlayLayer* layer = nullptr;
    ~Fields() {
        if (layer) leaveLevel(layer, false);
    }
};

// called once the level is loaded, before the first frame
void setupHasCompleted(){
    PlayLayer::setupHasCompleted();
    g_activeLayer = this;
    m_fields->layer = this;
    Engine::get().attach(this);
    Engine::get().captureFresh(this);
    collectTransformCandidates(this);
    ap::Overlay::attach(this);
    ap::Recorder::get().onLevelLoaded(this);
    SimPlanner::get().onLevelLoaded(this);
    ap::Editor::get().onLevelLoaded(this);
    ap::InputRecorder::get().onLevelLoaded(this);
    g_safe = SafeState{this};
    g_worldStartPos = m_startPosObject;
}

// sets everything up again for a new start position
void restartFromNewStart() {
    auto& engine = Engine::get();
    SimPlanner::get().stop();
    engine.endEdit();
    engine.stopPlayback();
    g_worldStartPos = m_startPosObject;
    PlayLayer::resetLevel();
    Engine::s_rngAligned = false;
    ap::applyAreaRandom(this);
    engine.captureFresh(this);
    ap::Recorder::get().onLevelLoaded(this);
    SimPlanner::get().onLevelLoaded(this);
    ap::Editor::get().onLevelLoaded(this);
    ap::InputRecorder::get().onLevelLoaded(this);
    g_safe = SafeState{this};
    engine.onResetLevel(this);
    if (m_startPosObject) {
        auto const pos = m_startPosObject->getPosition();
        ap::Log::printf("start position changed: the simulator now starts at x {:.1f}, y {:.1f}", pos.x, pos.y);
    } else
        ap::Log::print("start position removed: the simulator now starts at the level start");
}

//new attempt: keep the rng and the start state in sync with the simulator
void resetLevel() {
    auto& engine = Engine::get();
    if (engine.restoring()) {
        auto* statsManager = GameStatsManager::sharedState();
        int const totalAttempts = statsManager->getStat("2");
        int const levelAttempts = m_level ? static_cast<int>(m_level->m_attempts.value()) : 0;
        Engine::s_seedNextReset = engine.playing() || SimPlanner::get().phase() == SimPlanner::Phase::Live;
        PlayLayer::resetLevel();
        if (engine.playing() || SimPlanner::get().phase() == SimPlanner::Phase::Live)
            Engine::alignRngAfterReset(this);
        else
            Engine::s_rngAligned = false;
        ap::applyAreaRandom(this);
        statsManager->setStat("2", totalAttempts);
        if (m_level) m_level->m_attempts = levelAttempts;
        engine.onResetLevel(this);
        return;
    }
    if (m_startPosObject != g_worldStartPos) {
        restartFromNewStart();
        return;
    }
    bool const controlledReset = engine.playing() || SimPlanner::get().phase() == SimPlanner::Phase::Live;
    if (m_startPosObject && (controlledReset || ap::InputRecorder::get().enabled() || ap::Recorder::get().enabled())) {
        if (m_checkpointsDict) m_checkpointsDict->removeAllObjects();
        if (controlledReset) m_gameState.m_totalTime = 0.0;
    }
    engine.onPreResetLevel(this);
    SimPlanner::get().onPreRealReset(this);
    if (engine.playing() || SimPlanner::get().phase() == SimPlanner::Phase::Live) Engine::seedTpRng(Engine::kTpSeed);
    ap::Recorder::get().onPreReset(this);
    int const stepsBefore = engine.stepCounter();
    safeRestoreJumps(this);
    auto* safeStatsManager = GameStatsManager::sharedState();
    int const safeTotalAttempts = safeStatsManager->getStat("2");
    int const safeLevelAttempts = m_level ? static_cast<int>(m_level->m_attempts.value()) : 0;
    Engine::s_seedNextReset = engine.playing() || SimPlanner::get().phase() == SimPlanner::Phase::Live;
    PlayLayer::resetLevel();
    bool const controlled = engine.playing() || SimPlanner::get().phase() == SimPlanner::Phase::Live;
    // the attempt after a setup attempt starts from what that one left, which the check doesn't know
    bool const wasSetup = engine.inSetup();
    safeNewAttempt(this, controlled || engine.active());
    if (controlled && ap::Settings::get().safeMode) {
        safeStatsManager->setStat("2", safeTotalAttempts);
        if (m_level) m_level->m_attempts = safeLevelAttempts;
    }
    if (controlled)
        Engine::alignRngAfterReset(this);
    else
        Engine::s_rngAligned = false;
    if (controlled) engine.checkResetSteps(this, stepsBefore);
    ap::applyAreaRandom(this);
    if (controlled) {
        engine.applyFresh(this);
        m_resumeTimer = 0;
    }
    engine.onResetLevel(this);
    ap::Editor::get().onNewAttempt();
    ap::InputRecorder::get().onNewAttempt(this);
    SimPlanner::get().onRealReset(this);
    ap::PathCheck::get().onReset(controlled && !(wasSetup && !engine.inSetup()));
    ap::Recorder::get().onReset(this);
}

// death: let the engine drop it, notify the mod, and keep safe mode attempts out of the stats
void destroyPlayer(PlayerObject* player, GameObject* object) {
    if (Engine::get().onDestroyPlayer(this, player, object)) return;
    if (object != m_anticheatSpike && player && !player->m_isDead) {
        ap::Recorder::get().onDeath(this, player, object, Engine::get().curStep());
        ap::PathCheck::get().finish("death");
        SimPlanner::get().onRealDeath(this, Engine::get().curStep(), object);
        ap::InputRecorder::get().onDeath(this, Engine::get().curStep());
    }
    bool const safe = object != m_anticheatSpike && safeBlocks(this);
    if (safe) safeRestoreJumps(this);
    bool const wasTest = m_isTestMode;
    if (safe) m_isTestMode = true;
    bool const fixProgress = ap::tps_bypass::isActive() && m_level && m_level->m_timestamp > 0;
    unsigned int const oldProgress = m_gameState.m_currentProgress;
    if (fixProgress) {
        m_gameState.m_currentProgress = static_cast<unsigned int>(std::max<long long>(0, std::llround(m_gameState.m_levelTime * 480.0)));
    }
    PlayLayer::destroyPlayer(player, object);
    if (fixProgress) m_gameState.m_currentProgress = oldProgress;
    if (safe) m_isTestMode = wasTest;
}

// level end: same as destroyPlayer, the completion doesn't count in safe mode
void levelComplete() {
    finishPlaybackCheck();
    if (Engine::get().onLevelComplete(this)) return;
    ap::Recorder::get().onComplete(Engine::get().curStep());
    ap::PathCheck::get().finish("level complete");
    SimPlanner::get().onRealComplete(this, Engine::get().curStep());
    ap::InputRecorder::get().onComplete(this, Engine::get().curStep());
    bool const safe = safeBlocks(this);
    if (safe) safeRestoreJumps(this);
    bool const wasTest = m_isTestMode;
    if (safe) m_isTestMode = true;
    bool const fixCommandIndex = ap::tps_bypass::isActive();
    unsigned int const oldCommandIndex = m_gameState.m_commandIndex;
    if (fixCommandIndex) {
        m_gameState.m_commandIndex = static_cast<unsigned int>(std::max<long long>(0, std::llround(m_gameState.m_levelTime * 480.0)));
    }
    PlayLayer::levelComplete();
    if (fixCommandIndex) m_gameState.m_commandIndex = oldCommandIndex;
    if (safe) m_isTestMode = wasTest;
}

// 2.2091 timestamp progress bar reads m_currentProgress / (timestamp * 2) (480/s at 240 TPS)
void updateProgressbar() {
    if (ap::tps_bypass::isActive() && m_level && m_level->m_timestamp > 0) {
        unsigned int const oldProgress = m_gameState.m_currentProgress;
        m_gameState.m_currentProgress = static_cast<unsigned int>(std::max<long long>(0, std::llround(m_gameState.m_levelTime * 480.0)));
        PlayLayer::updateProgressbar();
        m_gameState.m_currentProgress = oldProgress;
        return;
    }
    PlayLayer::updateProgressbar();
}

// no end animation when the engine skipped the completion
void playEndAnimationToPos(cocos2d::CCPoint pos) {
    finishPlaybackCheck();
    if (Engine::get().onLevelComplete(this)) return;
    PlayLayer::playEndAnimationToPos(pos);
}

// the engine finishes restoring its state after a checkpoint load
void loadFromCheckpoint(CheckpointObject* cp) {
    PlayLayer::loadFromCheckpoint(cp);
    Engine::get().onLoadFromCheckpoint(this);
}

// no checkpoints while the engine drives the ticks
CheckpointObject* markCheckpoint() {
    if (Engine::get().active()) return nullptr;
    return PlayLayer::markCheckpoint();
}

// same as markCheckpoint
void storeCheckpoint(CheckpointObject* cp) {
    if (Engine::get().active()) return;
    PlayLayer::storeCheckpoint(cp);
}

// no music during internal resets and offline runs
void startMusic() {
    if (Engine::get().suppressCosmetics()) return;
    PlayLayer::startMusic();
}

// no spawn circle during internal resets and offline runs
void spawnCircle() {
    if (Engine::get().suppressCosmetics()) return;
    PlayLayer::spawnCircle();
}

// no "Attempt N" label update during internal resets and offline runs
void updateAttempts() {
    if (Engine::get().suppressCosmetics()) return;
    PlayLayer::updateAttempts();
}

// leaving the level: forget everything that points to it before it gets destroyed
void onQuit() {
    leaveLevel(this, true);
    PlayLayer::onQuit();
}
}
;

namespace {
    // true when the mod is playing (macro playback or live bot)
    bool modPlays() { return Engine::get().playing() || SimPlanner::get().phase() == SimPlanner::Phase::Live; }

    // slot of the player, a new one is given if create is true
    DashArt* dashArtOf(PlayerObject* player, bool create) {
        for (auto& slot : s_dashArt)
            if (slot.p == player) return &slot;
        if (!create) return nullptr;
        for (auto& slot : s_dashArt) {
            if (!slot.p) {
                slot.p = player;
                return &slot;
            }
        }
        s_dashArt[1] = DashArt{player};
        return &s_dashArt[1];
    }

    // true for the modes where the icon spins during a dash (cube and ball)
    bool dashIconMode(PlayerObject* player) {
        return !player->m_isShip && !player->m_isBird && !player->m_isDart && !player->m_isSwing &&
                !player->m_isRobot && !player->m_isSpider && !player->m_isPlatformer;
    }
}

class $modify(APPlayerObject, PlayerObject){
// dash start: the game sets the icon rotation to 0 here, so save it first
#ifdef GEODE_IS_IOS
// updateDashArt is part of this function there
void startDashing(DashRingObject* ring){
    PlayerObject::startDashing(ring);
#else
void updateDashArt(){
    PlayerObject::updateDashArt();
#endif
    if (m_isDashing && dashIconMode(this)) {
        if (auto* slot = dashArtOf(this, true)) {
            slot->step = Engine::get().curStep();
            slot->sign = ((m_isSideways != m_isUpsideDown) ? -1.f : 1.f) * m_gravityMod;
        }
    }
}

// dash end: the game reads the icon rotation here, so set it to the simulator's value first
void stopDashing() {
    if (m_isDashing && dashIconMode(this) && m_iconSprite && modPlays()) {
        if (auto* slot = dashArtOf(this, false)) {
            int const frames = std::max(0, Engine::get().curStep() - slot->step - 1);
            double const tps = ap::Settings::get().effectiveTps();
            m_iconSprite->setRotation(slot->sign * (288.f / 0.3f) * (1.f / static_cast<float>(tps)) * static_cast<float>(frames));
        }
    }
    PlayerObject::stopDashing();
}

// no spawn effect during internal resets and offline runs
void playSpawnEffect() {
    if (Engine::get().suppressCosmetics()) return;
    PlayerObject::playSpawnEffect();
}

// no spawn circle during internal resets and offline runs
void spawnCircle() {
    if (Engine::get().suppressCosmetics()) return;
    PlayerObject::spawnCircle();
}
}
;

class $modify(APPauseLayer, PauseLayer){
    // going to the editor leaves the level without onQuit, so do the same cleanup here
void goEdit(){
    leaveLevel(PlayLayer::get(), true);
    PauseLayer::goEdit();
    }
};

class $modify(APEndLevelLayer, EndLevelLayer){
    // going to the editor from the end screen leaves the level without onQuit or PauseLayer::goEdit
void goEdit(){
    leaveLevel(PlayLayer::get(), true);
    EndLevelLayer::goEdit();
    }
};

namespace {
    double g_frameGameSec = 0.0;

    struct FrameScope {
        std::chrono::steady_clock::time_point t0;
        int steps0;

        // starts timing a frame
        explicit FrameScope(int startSteps) : t0(std::chrono::steady_clock::now()), steps0(startSteps) {
            g_frameGameSec = 0.0;
        }

        // ends the frame timing, logs slow frames
        ~FrameScope() {
            static std::chrono::steady_clock::time_point s_last{};
            auto const now = std::chrono::steady_clock::now();
            double const hookSec = std::chrono::duration<double>(now - t0).count();
            double const frameSec = s_last == std::chrono::steady_clock::time_point{} ? 0.0 : std::chrono::duration<double>(t0 - s_last).count();
            s_last = t0;
            SimPlanner::get().frameTiming(frameSec, g_frameGameSec, std::max(0.0, hookSec - g_frameGameSec), Engine::get().stepCounter() - steps0);
        }
    };
}

class $modify(APBaseGameLayer, GJBaseGameLayer){
static void onModify(auto& self) {
    (void)self.setHookPriority("GJBaseGameLayer::getModifiedDelta", geode::Priority::VeryEarly);
}

#ifndef GEODE_IS_WINDOWS
// a new level just got its random values: see where the game draws them from
bool init() {
    if (!GJBaseGameLayer::init()) return false;
    ap::platform::observeLevelInit(this);
    return true;
}
#endif

// single double-precision accumulator when APT's TPS bypass patch is active
double getModifiedDelta(float dt) {
    if (!ap::tps_bypass::isActive()) return GJBaseGameLayer::getModifiedDelta(dt);

    bool const resuming = m_resumeTimer > 0;
    if (resuming) {
        CCDirector::sharedDirector();
        --m_resumeTimer;
        dt = 0.f;
    }

    int drivenSteps = 0;
    double drivenTps = 240.0;
    if (ap::tps_bypass::consumeDrivenStep(drivenSteps, drivenTps)) {
        if (resuming) {
            ap::tps_bypass::setExpectedSteps(1);
            return 0.0;
        }
        double tw = static_cast<double>(m_gameState.m_timeWarp);
        if (!(tw > 0.0) || tw > 1.0) tw = 1.0;
        m_extraDelta = 0.0;
        ap::tps_bypass::setExpectedSteps(std::max(1, drivenSteps));
        return static_cast<double>(drivenSteps) * (tw / drivenTps);
    }

    double const tps = ap::tps_bypass::activeTps();
    double tw = static_cast<double>(m_gameState.m_timeWarp);
    if (!(tw > 0.0) || tw > 1.0) tw = 1.0;
    double const spt = tw / tps;
    double const totalDelta = static_cast<double>(dt) + m_extraDelta;
    long long rawSteps = std::llround(totalDelta / spt);
    if (rawSteps < 0) rawSteps = 0;
    int const steps = static_cast<int>(std::min<long long>(rawSteps, std::numeric_limits<int>::max() / 2));
    double const newDelta = static_cast<double>(steps) * spt;
    m_extraDelta = totalDelta - newDelta;
    ap::tps_bypass::setExpectedSteps(std::max(1, steps));
    return newDelta;
}

// not a hook: the original update, timed for FrameScope
void apGameUpdate(float delta){
    auto const start = std::chrono::steady_clock::now();
    int const stepsBefore = Engine::get().stepCounter();
    GJBaseGameLayer::update(delta);
    // a reset in between counts from 0 again
    if (ap::platform::kPathCheck && m_resumeTimer <= 0) {
        auto* pl = PlayLayer::get();
        if (int const played = Engine::get().stepCounter() - stepsBefore; played > 0 && pl && pl->m_player1 && !pl->m_player1->m_isDead && !pl->m_hasCompletedLevel)
            ap::tps_bypass::checkPlayedSteps(played);
    }
    g_frameGameSec += std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// not a hook: drives an exact step count at tps without double-accumulation or rounding mismatch
void apGameUpdateExact(int steps, float timeWarp, double tps) {
    float const delta = static_cast<float>(static_cast<double>(steps) * static_cast<double>(timeWarp) / tps);
    ap::tps_bypass::DrivenStepScope const scope(steps, tps);
    apGameUpdate(delta);
}

// game loop: decides how many physics steps the game plays this frame when the mod is playing
void update(float dt) {
    auto& engine = Engine::get();
    auto* pl = PlayLayer::get();
    if (!pl || this != static_cast<GJBaseGameLayer*>(pl)) return GJBaseGameLayer::update(dt);
    if (engine.inStep()) return GJBaseGameLayer::update(dt);
    if (ap::Editor::get().active()) {
        ap::Editor::get().frame(pl, dt);
        return;
    }

    FrameScope const frameScope(engine.stepCounter());
    auto& planner = SimPlanner::get();
    planner.frame(pl);
    safeObserve(pl);
    if (planner.frozen()) {
        pausePlayerActions(pl);
        refreshUi(pl);
        return;
    }
    resumePlayerActions();
    ap::Editor::get().beforeFrame(pl);
    if (planner.phase() == SimPlanner::Phase::Live || engine.playing()) {
        if (g_cadenceLayer != pl) {
            g_cadenceLayer = pl;
            g_cadenceAcc = 0.0;
        }
        float timeWarp = pl->m_gameState.m_timeWarp;
        if (!(timeWarp > 0.f) || timeWarp > 1.f) timeWarp = 1.f;
        double const tps = ap::Settings::get().effectiveTps();
        int const cadence = (tps == 240.0) ? ap::sim::kModCadence : std::max(1, static_cast<int>(std::llround(tps / 60.0)));
        if (!planner.fixedCadence() && engine.stepCounter() >= cadence) {
            if (g_cadenceAcc > 0.0) {
                pl->m_extraDelta += g_cadenceAcc;
                g_cadenceAcc = 0.0;
            }
            if (int const budget = planner.liveStepBudget(); budget < std::numeric_limits<int>::max()) {
                double const neededSteps = (static_cast<double>(dt) + pl->m_extraDelta) * tps / static_cast<double>(timeWarp);
                if (neededSteps > static_cast<double>(budget) + 0.5) {
                    pl->m_extraDelta = 0.0;
                    if (budget >= 1) apGameUpdateExact(budget, timeWarp, tps);
                    refreshUi(pl);
                    return;
                }
            }
            apGameUpdate(dt);
            refreshUi(pl);
            return;
        }
        double const frameDt = (tps == 240.0)
            ? static_cast<double>(static_cast<float>(cadence) * timeWarp / 240.f)
            : (static_cast<double>(cadence) * static_cast<double>(timeWarp) / tps);
        g_cadenceAcc += static_cast<double>(dt) + pl->m_extraDelta;
        pl->m_extraDelta = 0.0;
        int frames = static_cast<int>(g_cadenceAcc / frameDt);
        g_cadenceAcc -= static_cast<double>(frames) * frameDt;
        if (int const budget = planner.liveStepBudget(); budget / cadence < frames) {
            frames = std::max(budget / cadence, 0);
            g_cadenceAcc = 0.0;
        }
        for (int i = 0; i < frames && PlayLayer::get() == pl; ++i) {
            pl->m_extraDelta = 0.0;
            apGameUpdateExact(cadence, timeWarp, tps);
        }
        refreshUi(pl);
        return;
    }
    apGameUpdate(dt);
    refreshUi(pl);
}

// move step of the game, plus the node copy the simulator expects every step
void processMoveActionsStep(float dt, bool visibleFrame) {
    GJBaseGameLayer::processMoveActionsStep(dt, visibleFrame);
    if (!visibleFrame && modPlays()) {
        if (auto* pl = PlayLayer::get(); pl && this == static_cast<GJBaseGameLayer*>(pl)) resyncGameplayObjects(this);
    }
}

// start of each tick: count it and let the recorder and the planner read the real player
void processCommands(float dt, bool isHalfTick, bool isLastTick) {
    auto& engine = Engine::get();
    engine.onProcessCommands(this, isHalfTick);
    if (!isHalfTick && !engine.active() && !engine.restoring()) {
        if (auto* pl = PlayLayer::get(); pl && this == static_cast<GJBaseGameLayer*>(pl)) {
            ap::Recorder::get().onTick(pl, engine.curStep(), isLastTick);
            ap::PathCheck::get().onTick(pl, engine.curStep());
            SimPlanner::get().onRealTick(pl, engine.curStep());
        }
    }
    GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
}

// inject the macro or live bot inputs before the game handles the queued buttons
void processQueuedButtons(float dt, bool clearInputQueue) {
    if (ap::Editor::get().active()) {
        ap::Editor::get().injectInput(this, Engine::get().curStep());
        GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);
        return;
    }
    ap::InputRecorder::get().onQueuedButtons(this, Engine::get().curStep());
    Engine::get().onProcessQueuedButtons(this);
    SimPlanner::get().onQueuedButtons(this, Engine::get().curStep());
    if (modPlays()) ap::PathCheck::get().onInputs(Engine::get().curStep(), Engine::get().playing() ? Engine::get().scriptButtons() : SimPlanner::get().sentButtons());
    ap::Recorder::get().onQueuedInputs(this);
    GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);
}
}
;

class $modify(APEffectManager, GJEffectManager){
        // optimized objects only move on the last step of a frame, force every step when one that matters moves
        void prepareMoveActions(float dt, bool intermediate){if (intermediate && modPlays()){
                if (auto* pl = PlayLayer::get();
                    pl && pl->m_effectManager == this && SimPlanner::get().forceOptimizedMoves(Engine::get().curStep()))
                        intermediate = false;
}
GJEffectManager::prepareMoveActions(dt, intermediate);
}
}
;

class $modify(APEnhancedGameObject, EnhancedGameObject){
        // the mod resets m_totalTime each attempt, a negative animation time would crash random variant animations
        void updateSyncedAnimation(float totalTime, int frameIndex){
// the bindings' names do not say what updateSyncedAnimation uses these fields for
float start = std::bit_cast<float>(m_animationRandomizedStartValue);  // -m_totalTime when the animation started
float& wait = m_animationStart;      // current random wait between two cycles
float& cycleEnd = m_unk540;          // animation time at the end of the last cycle
float& waitSum = m_unk544;           // sum of the past waits
bool const waits = m_visible;        // true if the animation has random waits
float elapsed = totalTime + start;
if (waits) elapsed = elapsed + waitSum;
if (!(elapsed >= 0.f)) {
    m_animationRandomizedStartValue = std::bit_cast<int>(-totalTime);
    if (waits) {
        waitSum = 0.f;
        wait = 0.f;
        cycleEnd = 0.f;
    }
}
EnhancedGameObject::updateSyncedAnimation(totalTime, frameIndex);
}
}
;

class $modify(APFMOD, FMODAudioEngine){
    int playEffectAdvanced(std::string path, float speed, float unknown, float volume, float pitch, bool fastFourierTransform, bool reverb, int startMillis, int endMillis, int fadeIn,
                            int fadeOut, bool loopEnabled, int effectID, bool override, bool noPreload, int channelID, int uniqueID, float minInterval, int sfxGroup){
        if (Engine::get().active()) return 0;
        return FMODAudioEngine::playEffectAdvanced(path, speed, unknown, volume, pitch, fastFourierTransform, reverb, startMillis, endMillis, fadeIn, fadeOut, loopEnabled, effectID, override, noPreload, channelID, uniqueID, minInterval, sfxGroup);
}

// same as playEffectAdvanced
    int playEffect(std::string path) {
        if (Engine::get().active()) return 0;
        return FMODAudioEngine::playEffect(path);
    }
};

namespace ap::actions {
    // starts or stops the search
    void solve(bool live) { toggleSolve(live); }

    // starts or stops playing the last macro
    void play() { togglePlay(); }

    // calls the exportMacro above, not this one
    void exportMacro() { ::exportMacro(); }

    // starts or stops recording
    void record() { ap::Recorder::get().toggle(PlayLayer::get()); }

    // returns true while a macro is playing
    bool playing() { return Engine::get().playing(); }

    // plays a macro loaded from a .gdr file
    void playFile(MacroFile const& file) {
        auto* pl = PlayLayer::get();
        if (!pl) {
            Notification::create("Laplace: open the level first, then play the macro", NotificationIcon::Warning)->show();
            return;
        }
        if (SimPlanner::get().running()) {
            Notification::create("Laplace: stop the search first", NotificationIcon::Warning)->show();
            return;
        }
        int const levelId = pl->m_level ? static_cast<int>(pl->m_level->m_levelID.value()) : 0;
        if (file.levelId != 0 && levelId != 0 && file.levelId != levelId) {
            Notification::create(fmt::format("Laplace: this macro was made for {}", file.levelName.empty() ? "another level" : file.levelName), NotificationIcon::Warning, 3.f) ->show();
        }
        if (Engine::get().playing()) Engine::get().stopPlayback();
        SimPlanner::get().forgetRoute();
        Engine::get().startPlayback(file.macro);
    }
}

class $modify(APKeyboardDispatcher, CCKeyboardDispatcher){
    // handles the mod keys, and the path editor keys while it is open
    bool dispatchKeyboardMSG(enumKeyCodes key, bool down, bool repeat, double timestamp){auto& editor = ap::Editor::get();
    if (editor.active()) {
        bool const move = key == KEY_Left || key == KEY_Right || key == KEY_A || key == KEY_D;
        if (!repeat) editor.onKey(key, down);
        if (move) return true;
    }
    return CCKeyboardDispatcher::dispatchKeyboardMSG(key, down, repeat, timestamp);
    }
};

// builds the settings menu entries once the game has loaded
$on_game(Loaded) {
    ap::tps_bypass::init(ap::Settings::get().configuredTps(), ap::Settings::get().tpsBypass);
    if constexpr (ap::platform::kTouch) return;
    KeyboardInputEvent().listen([](KeyboardInputData& data) {
        auto& editor = ap::Editor::get();
        if (!editor.active()) return ListenerResult::Propagate;
        bool const move = data.key == KEY_Left || data.key == KEY_Right || data.key == KEY_A || data.key == KEY_D;
        if (data.action != KeyboardInputData::Action::Repeat)
            editor.onKey(data.key, data.action == KeyboardInputData::Action::Press);
        return move ? ListenerResult::Stop : ListenerResult::Propagate;
    },
    -1000000).leak();
    auto bind = [](char const* key, void (*action)()) {
        listenForKeybindSettingPresses(key, [action](Keybind const&, bool down, bool repeat, double) {
            if (!down || repeat || ap::ui::menuOpen()) return;
            action();
        });
    };
    bind("key-live", [] { ap::actions::solve(true); });
    bind("key-edit", [] { ap::Editor::get().toggle(); });
    bind("key-offline", [] { ap::actions::solve(false); });
    bind("key-play-macro", [] { ap::actions::play(); });
    bind("key-save-macro", [] { ap::actions::exportMacro(); });
    bind("key-record-game", [] { ap::actions::record(); });
    listenForKeybindSettingPresses("key-menu", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) ap::ui::toggleMenu();
    });
}

// resetLevel picks a random seed and shows the menu right after it: the earliest point where the seed can be replaced,
// before the random triggers that fire inside the reset draw from it
class $modify(APUILayer, UILayer) {
    void toggleMenuVisibility(bool visible) {
        Engine::seedRunningReset();
        UILayer::toggleMenuVisibility(visible);
    }
};
