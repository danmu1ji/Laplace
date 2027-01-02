// Declaration of the press timing check (robustifyPlan).

#pragma once
#include "gd.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

namespace ap::sim {

    struct RobustOptions {
        int maxShift = 8;
        int settle = 90;
        int maxHorizon = 360;
        int minPressGap = 8;
        bool apply = true;
        bool recoverySafe = false;
        bool waves = true;  // false leaves the clicks of a wave to centerWaves
        int recoveryHorizon = 84;
        int recoveryBeam = 20;
        double tps = 0.0;
        int threads = 1;
        double budgetSeconds = 0.0;  // clicks left after this much time stay where they are, 0: no limit
        std::function<void()> threadInit;
        std::function<void(double)> progress;  // share of the plan done, 0 to 1
    };

    struct RobustReport {
        int segments = 0;
        int moved = 0;
        int narrow = 0;
        int narrowRelease = 0;
        int noConverge = 0;
        double avgWindow = 0;
        int minWindow = 0;
        std::vector<int> windows;
        bool validated = false;
        int recoveryUsed = 0;
        int recoveryCentered = 0;
    };

    // Removes short releases and taps the path can do without (a late correction of a press made too early). In a wave the
    // whole stretch around them is flown again with the fewest and longest clicks that end in the same state. Keeps a
    // change only if the replayed path still completes and takes at least as many portals. `removed` counts the press or
    // release pairs taken out.
    std::vector<uint8_t> tidyPlan(Game const& start, std::vector<uint8_t> const& inputs, double tps, int* removed = nullptr,
                                  std::atomic<bool> const* cancel = nullptr, double budgetSeconds = 15.0,
                                  Game const* rejoin = nullptr, std::function<void(double)> const& progress = {});

    // Holds taps longer and lets go earlier before the next press, up to 70 ms, where that changes nothing of what
    // follows. Returns how many.
    int lengthenTaps(Game const& start, std::vector<uint8_t>& plan, double tps, int minPressGap, std::atomic<bool> const* cancel = nullptr);

    // Slides the straight lines of a wave to the middle of the room they have, one at a time; everything after a line plays
    // exactly as before. Returns how often a line was moved.
    int centerWaves(Game const& start, std::vector<uint8_t>& inputs, double tps, int minPressGap, double budgetSeconds,
                    std::atomic<bool> const* cancel = nullptr, std::function<void(double)> const& progress = {});

    // Live play: tidies and centers `inputs` (played from `start`) from index `first` on, keeping every change only if
    // the state after the last input stays exactly the same, so whatever was searched from there still holds. The search
    // waits meanwhile: `tidySeconds` limits it.
    void polishChunk(Game const& start, std::vector<uint8_t>& inputs, int first, bool tidy, bool center, int minPressGap,
                     double tps, double tidySeconds, std::atomic<bool> const* cancel = nullptr);

    std::vector<uint8_t> robustifyPlan(Game const& start, std::vector<uint8_t> const& inputs, RobustOptions const& opt, RobustReport* report = nullptr, std::atomic<bool> const* cancel = nullptr);

}
