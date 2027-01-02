// Long search: the background thread, its checkpoint in the save folder, and the hand over of the finished route.

#include "long_search.hpp"

#include "log.hpp"
#include "macro.hpp"
#include "paths.hpp"
#include "platform/platform.hpp"
#include "secret_report.hpp"
#include "settings.hpp"
#include "simplanner.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>

using namespace geode::prelude;

namespace ap {

    namespace {
        std::filesystem::path searchDir() { return saveDir() / "long-search"; }

        std::string duration(double seconds) {
            long long const s = static_cast<long long>(seconds);
            if (s < 60) return fmt::format("{} s", s);
            if (s < 3600) return fmt::format("{} min", s / 60);
            return fmt::format("{} h {:02} min", s / 3600, s / 60 % 60);
        }
    }

    namespace {
        // default attempt count for a fresh level: a long search runs across sessions and attempts
        constexpr int kDefaultAttempts = 2;

        bool isLevel(PlayLayer* pl, int id, std::string const& name) {
            return pl && pl->m_level && static_cast<int>(pl->m_level->m_levelID.value()) == id &&
                   std::string_view(pl->m_level->m_levelName) == name;
        }

        // reads persistent items and timers from the open level on the game thread
        void readPersistentContext(PlayLayer* pl, std::vector<std::pair<int, int>>& items,
                                   std::vector<std::pair<int, double>>& timers) {
            items.clear();
            timers.clear();
            if (!pl || !pl->m_effectManager) return;
            auto* effectManager = pl->m_effectManager;
            for (auto const& [k, v] : effectManager->m_persistentItemCountMap) items.emplace_back(k, v);
            std::sort(items.begin(), items.end());
            for (int k : effectManager->m_persistentTimerItemSet) timers.emplace_back(k, 0.0);
            std::sort(timers.begin(), timers.end());
        }
    }

    LongSearch& LongSearch::get() {
        static LongSearch* const search = new LongSearch();
        return *search;
    }

    bool LongSearch::hasSaved() {
        auto* pl = PlayLayer::get();
        auto const& planner = SimPlanner::get();
        if (!pl || !planner.hasWorld()) return false;
        // the copy and its hash take a while on large levels; only the files of local levels have the hash in their name
        if (std::error_code ec; pl->m_level && pl->m_level->m_levelID.value() > 0 &&
                                !std::filesystem::exists(sim::campaignFile(searchDir(), planner.startGame(), Settings::get().effectiveTps()), ec)) return false;
        std::vector<std::pair<int, int>> items;
        std::vector<std::pair<int, double>> timers;
        readPersistentContext(pl, items, timers);
        sim::Game start;
        auto const world = planner.copyStart(start, std::move(items), std::move(timers), kDefaultAttempts);
        if (!world) return false;
        sim::CampaignCheckpoint saved;
        return sim::loadCheckpoint(sim::campaignFile(searchDir(), start), start, saved) == sim::CheckpointLoad::Ok;
    }

    bool LongSearch::start(PlayLayer* pl, std::string& why) {
        if (running()) {
            why = "The long search is already running.";
            return false;
        }
        if (!pl) {
            why = "Open the level first.";
            return false;
        }
        if (pl->m_isPlatformer) {
            why = "Platformer levels are not supported.";
            return false;
        }
        std::vector<std::pair<int, int>> items;
        std::vector<std::pair<int, double>> timers;
        readPersistentContext(pl, items, timers);
        auto& planner = SimPlanner::get();
        if (planner.running()) planner.stop();
        stop();
        m_world = planner.copyStart(m_start, std::move(items), std::move(timers), kDefaultAttempts);
        if (!m_world) {
            why = "This level could not be loaded into the simulator.";
            return false;
        }
        m_levelName = pl->m_level ? std::string(pl->m_level->m_levelName) : "level";
        m_levelId = pl->m_level ? static_cast<int>(pl->m_level->m_levelID.value()) : 0;

        auto const& settings = Settings::get();
        sim::CampaignOptions options;
        m_secretWays = settings.findSecretWays;
        options.beam.beamWidth = settings.beamWidth;
        options.beam.tps = m_world->tps;
        options.beam.centerClicks = settings.centerClicks;
        options.beam.humanClicks = settings.humanClicks;
        options.beam.antiSecretWay = settings.antiSecretWay || settings.findSecretWays;  // the detours start from a normal route
        options.beam.minPressGap = settings.minGapTicks();
        options.beam.scalePressGap = false;
        options.swift.on = settings.swiftClicks;
        options.swift.maxPressesPerTick = settings.maxPressesPerTick;
        options.beam.swift = options.swift;
        options.beam.maxCps = settings.maxCps;
        options.beam.maxRate = settings.maxStintRate;
        ThreadPlan const plan = backgroundThreadPlan();
        options.threads = plan.threads;
        options.beam.threadChoices = plan.choices;
        options.threadInit = platform::lowerThreadPriority;
        options.memoryMb = searchMemoryLimitMb();
        options.file = sim::campaignFile(searchDir(), m_start);
        options.resume = true;
        options.log = [](std::string const& text) { Log::printf("long search: {}", text); };
        options.progress = [this](sim::CampaignStatus const& status) {
            std::lock_guard<std::mutex> const lock(m_mx);
            m_status = status;
        };
        options.onRoute = [this](std::vector<uint8_t> const& route) { m_route.show(route); };
        m_route.start(m_start, platform::lowerThreadPriority);
        {
            std::lock_guard<std::mutex> const lock(m_mx);
            m_status = {};
            m_note.clear();
        }
        Log::printf("long search: started, {} threads, {} MB, {:g} TPS", options.threads, options.memoryMb, m_world->tps);
        m_cancel = false;
        m_running = true;
        m_thread = sim::Thread([this, options = std::move(options)]() mutable {
            platform::lowerThreadPriority();
            auto result = sim::runCampaign(m_start, options, &m_cancel);
            if (!result.started && !m_cancel.load()) {
                // damaged file or changed level: it can't be continued, so keep it under another name and start over
                Log::printf("long search: the saved search can't be used ({}), starting over", result.error);
                std::string const note = result.load == sim::CheckpointLoad::OtherLevel
                                                 ? "The level or its starting state changed, so the search started over."
                                                 : "The saved search was damaged, so it started over.";
                {
                    std::lock_guard<std::mutex> const lock(m_mx);
                    m_note = note;
                }
                options.resume = false;
                result = sim::runCampaign(m_start, options, &m_cancel);
            }
            finish(std::move(result), options.beam);
        });
        return true;
    }

    void LongSearch::stop() {
        m_cancel = true;
        if (m_thread.joinable()) m_thread.join();
        m_cancel = false;
        m_route.clear();
    }

    // end of the search thread: status, macro file, and the macro itself on the game thread
    void LongSearch::finish(sim::CampaignResult result, sim::SearchOptions options) {
        bool const failed = !result.started && !m_cancel.load();
        {
            std::lock_guard<std::mutex> const lock(m_mx);
            if (result.started) m_status = result.status;
            if (failed) m_note = "Can't start: " + result.error + ".";
        }
        Log::printf("long search: {} at {:.2f} % (tick {}), {} searched, {} walls passed",
                    result.completed ? "complete" : failed ? "failed" : "stopped", result.status.percent, result.status.tick,
                    duration(result.status.elapsed), result.status.walls);
        if (result.completed) {
            m_route.finish(m_start, result.inputs);
            std::vector<uint8_t> const route = m_secretWays ? result.inputs : std::vector<uint8_t>{};
            Loader::get()->queueInMainThread([name = m_levelName, id = m_levelId, tps = m_world->tps, seed = m_start.rngSeed,
                                              random = m_world->hasRandom || m_world->tpMulti, known = result.alreadyComplete,
                                              route = m_route.points(),
                                              inputs = std::move(result.inputs)] {
                Macro const macro = macroFromInputs(inputs, tps, random, seed);
                if (!known) {
                    auto const saved = macro.exportGDR(saveDir() / "macros", name, id, Mod::get()->getVersion().toVString());
                    if (saved) Log::printf("long search: macro saved: {}", pathText(saved.unwrap().filename()));
                    else Log::printf("long search: macro not saved: {}", saved.unwrapErr());
                }

                auto* pl = PlayLayer::get();
                bool const here = isLevel(pl, id, name) && !SimPlanner::get().running();
                if (here) SimPlanner::get().setMacro(macro, static_cast<int>(inputs.size()), route);
                Notification::create(here ? fmt::format("Laplace: route found! {} plays it", keyName(Action::Play))
                                          : fmt::format("Laplace: route found for {}! Load it from the menu", name),
                                     NotificationIcon::Success, 5.f)->show();
            });
            if (m_secretWays) {
                ThreadPlan const plan = backgroundThreadPlan();
                options.threads = plan.threads;
                options.threadChoices = plan.choices;
                options.threadInit = platform::lowerThreadPriority;
                std::string const text = secret_report::check(m_levelName, m_start, route, options, m_cancel, [this](int percent, int) {
                    std::lock_guard<std::mutex> const lock(m_mx);
                    m_note = fmt::format("Looking for secret ways... {}%", percent);
                });
                {
                    std::lock_guard<std::mutex> const lock(m_mx);
                    m_note.clear();
                }
                if (!text.empty()) Loader::get()->queueInMainThread([text] { Notification::create(text, NotificationIcon::Info, 6.f)->show(); });
            }
        } else {
            m_route.stop();
        }
        m_running = false;
    }

    sim::RoutePoints LongSearch::routePoints(PlayLayer* pl) const {
        return running() && isLevel(pl, m_levelId, m_levelName) ? m_route.points() : nullptr;
    }

    std::string LongSearch::statusText() const {
        std::lock_guard<std::mutex> const lock(m_mx);
        auto const& s = m_status;
        std::string text;
        if (!running() && s.elapsed <= 0) text = "Not running.";
        else if (running() && s.elapsed <= 0) text = "Starting...";
        else if (s.percent >= 100.0) text = fmt::format("Route found after {}.", duration(s.elapsed));
        else
            text = fmt::format("{}Best: {:.2f} %, {} searched\nNo progress for {}, {} hard parts passed", running() ? "" : "Stopped. ",
                               s.percent, duration(s.elapsed), duration(s.sinceProgress), s.walls);
        if (!s.saveError.empty()) text += "\nNot saved: " + s.saveError;
        if (!m_note.empty()) text += "\n" + m_note;
        return text;
    }

    std::string LongSearch::shortStatus() const {
        std::lock_guard<std::mutex> const lock(m_mx);
        return fmt::format("Laplace: long search of {} - best {:.2f} %, {}", m_levelName, m_status.percent, duration(m_status.elapsed));
    }

}
