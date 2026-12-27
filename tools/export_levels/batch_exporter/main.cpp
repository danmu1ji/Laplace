// Temporary standalone Geode mod: local.apt-batch-exporter
// Reads queue.jsonl, loads each level through real GD 2.2091 PlayLayer::scene(level, false),
// invokes APT's exact ap::buildWorld + ap::writeWorld on setupHasCompleted(),
// writes JSONL results to export_log.jsonl, and exits cleanly after batch completes.

#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <matjson.hpp>

#include "world_export.hpp"
#include "log.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace geode::prelude;

namespace {

    struct QueueItem {
        int levelId = 0;
        std::string name;
        std::string rawPath;
        std::string outDir;
        std::string tag;
        int gameVersion = 0;
        bool twoPlayer = false;
        int lengthCode = 0;
        int approxObjects = 0;
        int levelVersion = 1;
        int songId = 0;
        int audioTrack = 0;
        int coins = 0;
        int stars = 0;
        int demon = 0;
    };

    struct ExporterState : public CCObject {
        std::filesystem::path queuePath = "Z:\\tmp\\apt_batch\\queue.jsonl";
        std::filesystem::path logPath = "Z:\\tmp\\apt_batch\\export_log.jsonl";
        std::filesystem::path currentPath = "Z:\\tmp\\apt_batch\\current_level.json";
        std::vector<QueueItem> queue;
        size_t nextIndex = 0;
        int exportedThisRun = 0;
        int maxPerRun = 30;
        bool started = false;
        bool waitingForSetup = false;
        bool transitioning = false;
        QueueItem activeItem;
        std::chrono::steady_clock::time_point activeStart;
        std::chrono::steady_clock::time_point launchTime;
        CCScene* dummyScene = nullptr;

        static ExporterState& get() {
            static ExporterState* inst = nullptr;
            if (!inst) {
                inst = new ExporterState();
                inst->launchTime = std::chrono::steady_clock::now();
                if (auto* envQ = std::getenv("APT_BATCH_QUEUE"); envQ && *envQ) inst->queuePath = envQ;
                if (auto* envL = std::getenv("APT_BATCH_LOG"); envL && *envL) inst->logPath = envL;
                if (auto* envC = std::getenv("APT_BATCH_CURRENT"); envC && *envC) inst->currentPath = envC;
                if (auto* envM = std::getenv("APT_BATCH_MAX"); envM && *envM) inst->maxPerRun = std::max(1, std::atoi(envM));
            }
            return *inst;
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

        void writeCurrent(QueueItem const& item) {
            std::error_code ec;
            std::filesystem::create_directories(currentPath.parent_path(), ec);
            std::ofstream out(currentPath, std::ios::out | std::ios::trunc);
            if (out.is_open()) {
                auto obj = matjson::makeObject({
                    {"level_id", item.levelId},
                    {"tag", item.tag},
                    {"name", item.name},
                    {"raw_path", item.rawPath},
                });
                out << obj.dump(matjson::NO_INDENTATION) << "\n";
                out.flush();
            }
        }

        void clearCurrent() {
            std::error_code ec;
            std::filesystem::remove(currentPath, ec);
        }

        void loadQueue() {
            queue.clear();
            std::ifstream in(queuePath);
            if (!in.is_open()) {
                log::error("batch-exporter: cannot open queue file {}", queuePath.string());
                return;
            }
            std::string line;
            while (std::getline(in, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
                if (line.empty()) continue;
                auto parsed = matjson::parse(line);
                if (!parsed.isOk()) {
                    log::error("batch-exporter: bad JSON line: {}", line);
                    continue;
                }
                auto const& v = parsed.unwrap();
                QueueItem it;
                it.levelId = static_cast<int>(v["level_id"].asInt().unwrapOr(0));
                it.name = v["name"].asString().unwrapOr("level");
                it.rawPath = v["raw_path"].asString().unwrapOr("");
                it.outDir = v["out_dir"].asString().unwrapOr("");
                it.tag = v["tag"].asString().unwrapOr(std::to_string(it.levelId));
                it.gameVersion = static_cast<int>(v["game_version"].asInt().unwrapOr(0));
                it.twoPlayer = v["two_player"].asBool().unwrapOr(false);
                it.lengthCode = static_cast<int>(v["length_code"].asInt().unwrapOr(0));
                it.approxObjects = static_cast<int>(v["approx_objects"].asInt().unwrapOr(0));
                it.levelVersion = static_cast<int>(v["level_version"].asInt().unwrapOr(1));
                it.songId = static_cast<int>(v["song_id"].asInt().unwrapOr(0));
                it.audioTrack = static_cast<int>(v["audio_track"].asInt().unwrapOr(0));
                it.coins = static_cast<int>(v["coins"].asInt().unwrapOr(0));
                it.stars = static_cast<int>(v["stars"].asInt().unwrapOr(0));
                it.demon = static_cast<int>(v["demon"].asInt().unwrapOr(0));
                if (it.levelId > 0 && !it.rawPath.empty() && !it.outDir.empty()) {
                    queue.push_back(std::move(it));
                }
            }
            log::info("batch-exporter: loaded {} queue item(s), maxPerRun={}", queue.size(), maxPerRun);
        }

        static std::string readFileTrim(std::string const& path) {
            std::ifstream in(std::filesystem::path(path), std::ios::binary);
            if (!in.is_open()) return {};
            std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
            return s;
        }

        void finishBatch(char const* reason) {
            clearCurrent();
            log::info("batch-exporter: finishing batch ({}), exported={} this run", reason, exportedThisRun);
            appendLog(matjson::makeObject({
                {"ev", "batch_done"},
                {"reason", std::string(reason)},
                {"exported_this_run", exportedThisRun},
            }));
            std::fflush(nullptr);
            std::_Exit(0);
        }

        void stepNext(float) {
            if (waitingForSetup) return;
            transitioning = false;
            if (exportedThisRun >= maxPerRun) {
                finishBatch("max_per_run");
                return;
            }
            while (nextIndex < queue.size()) {
                auto const& item = queue[nextIndex++];
                std::filesystem::path target = std::filesystem::path(item.outDir) / (item.tag + ".objects.jsonl");
                std::error_code ec;
                if (std::filesystem::exists(target, ec) && std::filesystem::file_size(target, ec) > 64) {
                    continue;
                }
                std::string raw = readFileTrim(item.rawPath);
                if (raw.empty()) {
                    appendLog(matjson::makeObject({
                        {"ev", "level"},
                        {"level_id", item.levelId},
                        {"tag", item.tag},
                        {"name", item.name},
                        {"status", "error"},
                        {"error", "empty_or_missing_raw_file"},
                    }));
                    continue;
                }

                // Mute audio to prevent playback/hangs during batch export
                if (auto* fmod = FMODAudioEngine::sharedEngine()) {
                    fmod->stopAllMusic(true);
                    fmod->stopAllEffects();
                    fmod->m_musicVolume = 0.f;
                    fmod->m_sfxVolume = 0.f;
                }

                activeItem = item;
                activeStart = std::chrono::steady_clock::now();
                waitingForSetup = true;
                writeCurrent(item);

                log::info("batch-exporter: loading [{}/{}] {} ({}) raw={}B", nextIndex, queue.size(), item.name, item.levelId, raw.size());

                auto* level = GJGameLevel::create();
                level->m_levelID = item.levelId;
                level->m_levelName = item.name;
                level->m_levelString = raw;
                level->m_gameVersion = item.gameVersion;
                level->m_twoPlayerMode = item.twoPlayer;
                level->m_levelLength = item.lengthCode;
                level->m_objectCount = item.approxObjects;
                level->m_levelVersion = item.levelVersion;
                level->m_songID = item.songId;
                level->m_audioTrack = item.audioTrack;
                level->m_coins = item.coins;
                level->m_stars = item.stars;
                level->m_demon = item.demon;
                level->m_levelType = GJLevelType::Saved;
                level->m_lowDetailModeToggled = false;
                level->m_isEditable = false;

                auto* scene = PlayLayer::scene(level, false);
                if (!scene) {
                    waitingForSetup = false;
                    clearCurrent();
                    appendLog(matjson::makeObject({
                        {"ev", "level"},
                        {"level_id", item.levelId},
                        {"tag", item.tag},
                        {"name", item.name},
                        {"status", "error"},
                        {"error", "playlayer_scene_null"},
                    }));
                    continue;
                }
                CCDirector::sharedDirector()->replaceScene(scene);
                return;
            }
            finishBatch("queue_complete");
        }

        void leavePlayLayer(float) {
            // Switch to a blank CCScene so PlayLayer destructor runs cleanly before next level
            if (!dummyScene) {
                dummyScene = CCScene::create();
                dummyScene->retain();
            }
            // Replace with a fresh empty scene so Cocos actually switches scenes
            CCDirector::sharedDirector()->replaceScene(CCScene::create());
            CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                schedule_selector(ExporterState::stepNext), this, 0.f, 0, 0.10f, false
            );
        }

        void onPlayLayerReady(PlayLayer* pl) {
            if (!waitingForSetup || transitioning) return;
            transitioning = true;

            auto const t0 = std::chrono::steady_clock::now();
            double const loadMs = std::chrono::duration<double, std::milli>(t0 - activeStart).count();

            int objCount = 0;
            int trigCount = 0;
            int extCount = 0;
            int startPosActive = 0;
            int groupParentsCount = 0;
            bool platformer = false;
            bool twoPlayer = false;
            int startMode = 0;
            float length = 0.f;
            int gdVersion = 0;
            size_t fileBytes = 0;
            std::string status = "ok";
            std::string errMsg;
            std::string outPathStr;

            try {
                auto w = ap::buildWorld(pl);
                objCount = static_cast<int>(w.objs.size());
                extCount = static_cast<int>(w.ext.size());
                for (auto const& o : w.objs) {
                    if (o.cls == 1) ++trigCount;
                }
                startPosActive = w.startPos.active ? 1 : 0;
                for (int p : w.exportParents) {
                    if (p >= 0) ++groupParentsCount;
                }
                platformer = w.platformer;
                twoPlayer = w.twoPlayer;
                startMode = w.startMode;
                length = w.length;
                gdVersion = w.gdVersion;

                std::filesystem::path outDir(activeItem.outDir);
                auto res = ap::writeWorld(w, pl, outDir, activeItem.tag);
                if (res.isOk()) {
                    auto outPath = res.unwrap();
                    outPathStr = outPath.string();
                    std::error_code ec;
                    fileBytes = static_cast<size_t>(std::filesystem::file_size(outPath, ec));
                    // Remove duplicate .levelstring.txt emitted by writeWorld (raw/ already stores exact strings)
                    std::filesystem::remove(outDir / (activeItem.tag + ".levelstring.txt"), ec);
                } else {
                    status = "error";
                    errMsg = res.unwrapErr();
                }
            } catch (std::exception const& e) {
                status = "error";
                errMsg = e.what();
            } catch (...) {
                status = "error";
                errMsg = "unknown_exception";
            }

            auto const t1 = std::chrono::steady_clock::now();
            double const exportMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

            appendLog(matjson::makeObject({
                {"ev", "level"},
                {"level_id", activeItem.levelId},
                {"tag", activeItem.tag},
                {"name", activeItem.name},
                {"status", status},
                {"error", errMsg},
                {"objects", objCount},
                {"triggers", trigCount},
                {"ext_props", extCount},
                {"group_parents", groupParentsCount},
                {"startpos_active", startPosActive},
                {"platformer", platformer},
                {"two_player", twoPlayer},
                {"start_mode", startMode},
                {"length", static_cast<double>(length)},
                {"gd_version", gdVersion},
                {"file_bytes", static_cast<int64_t>(fileBytes)},
                {"load_ms", loadMs},
                {"export_ms", exportMs},
                {"out_path", outPathStr},
            }));

            log::info("batch-exporter: [{}] {} ({}) objs={} trigs={} ext={} B={} load={:.0f}ms export={:.0f}ms {}",
                status, activeItem.name, activeItem.levelId, objCount, trigCount, extCount, fileBytes, loadMs, exportMs, errMsg);

            clearCurrent();
            waitingForSetup = false;
            ++exportedThisRun;

            // Stop any music/actions before leaving PlayLayer
            if (auto* fmod = FMODAudioEngine::sharedEngine()) {
                fmod->stopAllMusic(true);
                fmod->stopAllEffects();
            }
            pl->unscheduleAllSelectors();
            pl->stopAllActions();
            pl->removeAllObjects();

            CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                schedule_selector(ExporterState::leavePlayLayer), this, 0.f, 0, 0.05f, false
            );
        }
    };

} // namespace

class $modify(BatchMenuLayer, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        // Inert unless run_batch_export.py launched the game: a leftover install
        // must not quit GD on an ordinary start.
        auto const* queueEnv = std::getenv("APT_BATCH_QUEUE");
        if (!queueEnv || !*queueEnv) return true;
        auto& st = ExporterState::get();
        if (!st.started) {
            st.started = true;
            st.loadQueue();
            if (st.queue.empty()) {
                st.finishBatch("empty_queue");
            } else {
                CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
                    schedule_selector(ExporterState::stepNext), &st, 0.f, 0, 0.5f, false
                );
            }
        }
        return true;
    }
};

class $modify(BatchPlayLayer, PlayLayer) {
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        auto& st = ExporterState::get();
        if (st.waitingForSetup) {
            st.onPlayLayerReady(this);
        }
    }
};
