// Long search: keeps routing one level for hours, with checkpoints on disk.
#pragma once
#include "archive.hpp"
#include "gd.hpp"
#include "search.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace ap::sim {

    // what a checkpoint file holds; routes are furthest first
    struct CampaignCheckpoint {
        int levelId = 0;
        std::string levelName;
        double tps = 240.0;
        uint64_t levelHash = 0;
        bool completed = false;
        double elapsed = 0;        // seconds searched, over all sessions
        double sinceProgress = 0;  // seconds since the best route last got further
        long long steps = 0;
        int walls = 0;             // walls passed
        double wallDepth = 0;      // seconds of level where the current wall was met
        bool byTick = false;       // depth counts ticks, not x: some route of this level went backwards
        std::array<int, 2> fails{};       // runs that did not pass the current wall (beam, archive)
        std::array<double, 2> spent{};    // seconds spent at the current wall
        std::array<double, 2> passes{};   // recent walls passed, older ones count less
        std::vector<std::vector<uint8_t>> routes;
    };

    enum class CheckpointLoad { Ok, Missing, Corrupt, OtherLevel };

    // level content, start and settings that decide whether an old route still means anything
    uint64_t campaignLevelHash(Game const& start);
    // checkpoint path of this level inside `dir`, at the level's TPS unless given
    std::filesystem::path campaignFile(std::filesystem::path const& dir, Game const& start, double tps = 0, bool secretWays = false);
    // writes a temp file, then renames it over the old one: a crash leaves one of the two whole
    bool saveCheckpoint(std::filesystem::path const& file, CampaignCheckpoint const& checkpoint, std::string* err = nullptr);
    CheckpointLoad loadCheckpoint(std::filesystem::path const& file, Game const& start, CampaignCheckpoint& out,
                                  std::string* err = nullptr);
    // renames a checkpoint so a new search can't overwrite it, true if there is nothing left at `file`
    bool setCheckpointAside(std::filesystem::path const& file, std::filesystem::path* movedTo = nullptr);

    struct CampaignStatus {
        double elapsed = 0;
        double sinceProgress = 0;
        double percent = 0;
        int tick = 0;
        float x = 0.f;
        int walls = 0;
        int routes = 0;
        long long steps = 0;
        double stepsPerSecond = 0;
        bool archive = false;      // which search runs now
        std::string saveError;     // last checkpoint write error, empty when fine
    };

    struct CampaignOptions {
        SearchOptions beam;        // starting settings of the beam search, varied when a wall holds
        SwiftLimits swift;         // swift.on false: never use swifts
        int threads = 1;
        size_t memoryMb = 2048;
        uint64_t seed = 1;
        double maxSeconds = 0;     // limit of this session, 0: none
        long long maxSteps = 0;    // the same in simulated ticks: then no choice depends on the clock (one thread), 0: none
        std::filesystem::path file;  // checkpoint, empty: none
        bool resume = false;       // false: a checkpoint already there is set aside, not overwritten
        double saveSeconds = 30.0;
        std::function<void()> threadInit;
        std::function<void(CampaignStatus const&)> progress;  // about once a second, from another thread
        std::function<void(std::vector<uint8_t> const&)> onRoute;  // each new best route, also from a run that still works
        std::function<void(std::string const&)> log;
    };

    struct CampaignResult {
        bool started = false;      // false: the checkpoint was refused, see error; the file is untouched
        CheckpointLoad load = CheckpointLoad::Missing;
        bool resumed = false;
        std::string error;
        bool completed = false;
        bool alreadyComplete = false;  // the checkpoint held a complete route: nothing was searched
        std::vector<uint8_t> inputs;  // complete or furthest route from the start state
        CampaignStatus status;
    };

    // Alternates the beam search and the archive search until the level completes, `cancel` is set or time is up.
    // `start.world` must stay unchanged while it runs.
    CampaignResult runCampaign(Game const& start, CampaignOptions const& options, std::atomic<bool> const* cancel = nullptr);

}
