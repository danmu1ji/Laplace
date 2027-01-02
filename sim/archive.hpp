// Archive search: the way out of dead ends the beam search cannot pass.
#pragma once
#include "gd.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ap::sim {

    // limits of the inputs inside one tick
    struct SwiftLimits {
        bool on = true;
        int maxPressesPerTick = 3;
        int burst = 4;               // swifts available at once
        double perSecond = 16.0;     // swifts given back per second
    };

    struct ArchiveOptions {
        double tps = 240.0;
        int threads = 1;
        size_t memoryMb = 2048;
        uint64_t seed = 1;
        SwiftLimits swift;
        bool payTolls = true;
        bool keepLane = true;  // as in SearchOptions
        bool antiSecretWay = true;  // only its hard rule, see PortalRule
        bool soloPortals = true;    // also in parts for one player
        int maxCps = 16;  // as in SearchOptions
        double maxRate = 48.0;
        std::vector<uint8_t> priorInputs;  // played before the start state, their clicks count for the limits
        std::function<void()> threadInit;
    };

    struct ArchiveResult {
        bool completed = false;
        std::vector<uint8_t> inputs;  // furthest route from the start state, checked by replay
        int tick = 0;
        float x = 0.f;
        long long steps = 0;
    };

    // Floods the level without costs or kill rules from states stored every 0.25 s, going further back each time a wall
    // holds. Keeps its states between runs, so it can work in slices.
    class ArchiveSearch {
    public:
        ArchiveSearch(Game const& start, ArchiveOptions const& options);
        ~ArchiveSearch();

        // adds the states along a route (from the start state), up to where it breaks the click limits; safe between runs
        void addRoute(std::vector<uint8_t> const& inputs);
        // drops every state that takes one of these {x, y, y after it}; safe between runs
        void avoidTeleports(std::vector<std::array<float, 3>> teleports);
        // works for `seconds` (0: until cancelled), returns early when a route completes or reaches `stopTick` (0: none).
        // `maxSteps` (0: none) ends the run after that many simulated ticks: with one thread, the same result on every PC
        ArchiveResult run(double seconds, std::atomic<bool> const* cancel = nullptr,
                          std::function<void(ArchiveResult const&)> const& progress = {}, int stopTick = 0,
                          long long maxSteps = 0);
        // layers reached by each way to meet the last speed changes that is still being followed, see Impl::Front
        std::vector<int> openPhases() const;
        // up to `max` distinct routes to stored states, furthest first: enough to rebuild the archive with addRoute
        std::vector<std::vector<uint8_t>> routes(size_t max) const;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };

}
