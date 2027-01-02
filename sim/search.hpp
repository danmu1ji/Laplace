// Declaration of the path search and its options.

#pragma once
#include "archive.hpp"
#include "gd.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ap::sim {

    // how much simulating a second of a time budget stands for, where a budget in simulated ticks replaces the clock
    inline constexpr long kStepsPerSecond = 500'000;

    struct SearchOptions {
        int beamWidth = 150;
        int maxBeamWidth = 40000;
        int horizonTicks = 0;
        int minPressGap = 8;
        bool scalePressGap = true;
        float quantY = 2.f;
        float quantV = 0.5f;
        bool preferFewInputs = true;
        int pressCost = 4;
        float fragileGap = 2.f;
        int fragileCost = 1;
        float fragileObbGap = 6.f;
        int fragileObbCost = 4;
        int rotAmbCost = 200;
        int missedSpeedCost = 400;
        int trapTouchCost = 5000;
        int persistChangeCost = 4000;
        bool menuGoal = false;
        int missedOrbCost = 12;
        int missedPortalCost = 200;
        float waveExitReach = 400.f;
        int flyExitCap = 0;
        bool flyExitTries = true;
        int flyMissKill = 1;
        bool flyMissWaveOnly = true;
        float waveMissReach = 160.f;
        bool outsideMiss = false;
        float flyExitStep = 45.f;
        float flyExitAhead = 480.f;
        bool portalDebt = true;
        float tightGap = 4.f;
        int tightCost = 0;
        float tightGap2 = 1.5f;
        int tightCost2 = 0;
        int lateSpeedCost = 90;
        float lateSpeedGap = 6.f;
        int bandCost = 1;
        int boundCost = 1;
        int extentCost = 2;
        float extentMargin = 60.f;
        int emptyCost = 1;
        int awayKill = 120;
        int awayCost = 3;
        float awayRx = 300.f;
        float awayRy = 300.f;
        bool revisitKill = true;
        std::vector<std::array<float, 3>> priorPath;
        std::vector<uint8_t> priorInputs;  // played before the start state, their clicks count for the limits
        std::vector<int> mustTouch;
        bool pruneVoid = true;
        bool learnTouch = true;
        bool autoTouch = true;
        int robustnessLookahead = 0;
        int threads = 0;
        std::vector<int> threadChoices;
        double timeLimit = 0;
        long maxSteps = 0;  // simulated ticks the whole search may use, archive search included; 0: none
        double stallSeconds = 0;
        long maxTicks = 0;
        int commitInterval = 240;
        int commitLag = 2400;
        int softInterval = 240;
        int maxSoft = 14;
        std::atomic<int> const* playedTicks = nullptr;
        std::atomic<int> const* waitFor = nullptr;
        int minLead = 480;
        int minLeadLow = 48;
        int maxLead = 0;
        int leadResume = 1200;
        std::atomic<bool> const* starving = nullptr;
        std::atomic<bool>* holding = nullptr;
        int stuckKill = 960;
        float stuckMargin = 30.f;
        int escapeKill = 140;
        bool escapeRoof = false;
        int escapeCost = 0;
        int escapeGrace = 60;
        int escapeRoofCost = 3;
        bool payTolls = true;  // takes every orb of a set that only together opens a gate
        bool keepLane = true;  // two player duals: nobody flies far above or below the orbs and portals
        int adaptBeamK = 4;
        int adaptBeamMin = 40;
        bool speedSepGround = true;
        int slowMoCost = 0;
        bool floorReserve = false;
        double tps = 240.0;
        uint64_t tieSalt = 0;  // other order among equal states, for another try at the same place
        bool centerClicks = false;
        bool humanClicks = false;
        bool antiSecretWay = true;  // in two player parts also a hard rule, see PortalRule
        SwiftLimits swift;
        // Click limits of each player, as the Impossible Levels List has them. They hold on every rung, whatever minPressGap
        // (a preference) is lowered to. 0: no limit.
        int maxCps = 16;        // clicks in any second
        double maxRate = 48.0;  // clicks per second over any stint of 5 clicks or more
        bool twoPhaseDeath = true;
        // Offline only (the long search runs its own archive). The archive search takes over where the beam gives up or stays
        // stuck, and gives a prefix past the spot back to the beam. Needs a time limit or a cancel flag, and is off for searches bounded by ticks.
        bool archive = true;
        size_t archiveMemoryMb = 1024;
        CarryOverState carryOver;
        std::function<void(std::vector<uint8_t> const& prefix)> onPrefix;
        // The furthest route of a running search and its x, about once a second. Not called for the final result, nor for
        // routes that start after a setup death.
        std::function<void(std::vector<uint8_t> const& route, float x)> onRoute;
        std::function<void()> threadInit;
    };

    struct SearchStats {
        long ticksSimulated = 0;
        int maxLayer = 0;
        int widenings = 0;
        int softRestarts = 0;
        int hardPops = 0;
        double seconds = 0;
        double expandSeconds = 0;
        int threadsUsed = 0;
        double mergeSeconds = 0;
        double pausedSeconds = 0;
        long awayKills = 0;
        long revisitKills = 0;
        long stuckKills = 0;
        long escapeKills = 0;
        int debtRungs = 0;
        long adaptTicks = 0;
        long adaptNarrow = 0;
        int debtAccepted = 0;
        long debtTicks = 0;
        int archiveRuns = 0;       // times the archive search worked, and prefixes it gave to the beam
        int archiveHandOffs = 0;
        double archiveSeconds = 0;
    };

    struct SearchResult {
        bool success = false;
        int startTick = 0;
        std::vector<uint8_t> inputs;
        int endTick = 0;
        int presses = 0;
        std::string why;
        SearchStats stats;
        bool fromStart = false;
        bool menuDone = false;
        std::vector<std::pair<int, int>> persistAfter;
        bool hasSetup = false;
        int attempts = 1;
        std::vector<uint8_t> setupInputs;
        CarryOverState carryOver;
        int robustSegments = 0;
        int robustMoved = 0;
        int robustNarrow = 0;
        int robustMinWindow = 0;
        double robustAvgWindow = 0.0;
        int robustRecoveryUsed = 0;
        int robustRecoveryCentered = 0;
        bool robustValidated = false;
    };

    // part of a level where the player can leave the way the creator made
    struct SecretWay {
        int fromTick = 0;
        int toTick = 0;
        double from = 0.0;  // percent
        double to = 0.0;
        int portals = 0;    // game mode and speed portals flown past, in two player parts size and gravity portals too
        bool outside = false;
        std::vector<uint8_t> inputs;  // a route that takes it and is back on the way at its end, empty: the searched route does
    };
    // the parts where this route itself leaves the way
    std::vector<SecretWay> findSecretWays(Game const& start, std::vector<uint8_t> const& inputs);
    // Those and every detour from `route`, which finishes the level, that can be proved with the options of a search.
    // `whole`: false when the time limit or `cancel` ended it early.
    std::vector<SecretWay> searchSecretWays(Game const& start, std::vector<uint8_t> const& route, SearchOptions const& opt,
                                            std::atomic<bool> const* cancel = nullptr, std::function<void(int, int)> const& progress = {}, bool* whole = nullptr);
    // One secret way to look at next to the route it leaves: where its players are, tick by tick.
    struct SecretGhost {
        enum Mode : uint8_t { Cube, Ship, Ball, Ufo, Wave, Robot, Spider, Swing };
        struct Pose {
            float x = 0.f, y = 0.f, rotation = 0.f;
            Mode mode = Cube;
            bool mini = false, flipped = false, left = false;
            bool there = false;  // the second player: only while there are two
        };
        int fromTick = 0;      // of the first pose, 3 seconds before the way starts
        double from = 0.0;     // percent, as in the list
        bool escapes = false;  // left the level for good: the poses end shortly after that, else back on the route
        std::vector<std::array<Pose, 2>> poses;
    };
    // those of the ways with inputs of their own
    std::vector<SecretGhost> secretGhosts(Game const& start, std::vector<uint8_t> const& route, std::vector<SecretWay> const& ways);
    std::string secretWayText(SecretWay const& way);  // "34.6-38.0%: 12 portals skipped"

    struct DeathGimmickInfo {
        bool hasOnDeath = false;
        bool hasPersistent = false;
        bool hasDeathPersistentChain = false;
        bool hasGate = false;
        std::vector<int> onDeathUids;
        std::vector<int> directPersistUids;
        std::vector<int> persistItemIds;
        std::vector<int> persistTimerIds;
        std::vector<int> deathWrittenItems;
        std::vector<int> deathWrittenTimers;
        std::vector<int> gatedItems;
        std::vector<int> gatedTimers;
    };

    struct DeathSetupCandidate {
        std::vector<uint8_t> inputs;
        CarryOverState carryOver;
        int deathTick = 0;
        int killerUid = 0;
        bool writesGated = false;
        int extraPersistChanges = 0;
    };

    struct SwiftRules;
    // the click limits at the search's tick rate
    SwiftRules swiftRulesOf(SearchOptions const& opt, double tps);

    bool menuViolation(Game const& g);
    bool menuGoalReached(Game const& g);
    bool menuWanted(World const& w);
    std::vector<std::pair<int, int>> persistAfterOf(Game const& g);

    // `progress` gets the tick and the number of states; once the path is found it gets the percent of the click clean-up
    // and this instead of the number of states
    inline constexpr int kPolishing = -1;
    inline constexpr int kSecretWays = -2;  // the same for the percent of searchSecretWays

    SearchResult searchPath(Game const& start, SearchOptions const& opt, std::atomic<bool> const* cancel = nullptr, std::function<void(int, int)> const& progress = {});
    DeathGimmickInfo detectDeathGimmick(World const& w);
    std::vector<DeathSetupCandidate> findDeathSetupStates(
            Game const& start, DeathGimmickInfo const& info, SearchOptions const& opt,
            int maxCandidates = 4, std::atomic<bool> const* cancel = nullptr,
            std::function<void(int, int)> const& progress = {});
    SearchResult solveWithDeathGimmick(
            Game const& start, SearchOptions const& opt,
            std::atomic<bool> const* cancel = nullptr,
            std::function<void(int, int)> const& progress = {});

}
