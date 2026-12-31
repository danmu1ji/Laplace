// Limits and bookkeeping of swift inputs (several button inputs inside one tick).
#pragma once
#include "archive.hpp"
#include "gd.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ap::sim {

    inline constexpr int kMaxPressesPerTick = 5;

    // presses of one player (0 or 1) inside a tick, `held` is the button before it
    int pressesInTick(uint8_t buttons, int player, bool held);
    // presses of both players along a route
    int countPresses(std::vector<uint8_t> const& inputs, uint8_t held = 0);

    // SwiftLimits at one tick rate
    struct SwiftRules {
        SwiftRules() = default;
        // maxCps 0: no limit
        SwiftRules(SwiftLimits const& limits, double tps, int maxCps);

        bool on = false;
        int maxPresses = 1;
        float burst = 0.f;
        float perTick = 0.f;
        int spacing = 1;      // ticks between two swifts, 1/240 s
        int maxCps = 0;
        int bucketTicks = 30;
        int secondTicks = 240;
    };

    // What one player pressed lately. Presses are counted over the last 1 to 1.125 s, so a second with a swift in it
    // never holds more than maxCps presses.
    struct PressMeter {
        static constexpr int kBuckets = 9;

        float tokens = -1.f;  // swifts left, below 0: never used
        int tokenTick = 0;
        int lastSwift = -1000000;
        int bucket = -1000000;
        std::array<uint8_t, kBuckets> counts{};

        // freeRun: on a multi-activate orb, which fires again on every tick with a new press. Swifts may then follow each
        // other without the burst budget, only maxPresses and maxCps count.
        bool allows(int tick, int presses, bool swift, SwiftRules const& rules, bool freeRun = false) const;
        void note(int tick, int presses, bool swift, SwiftRules const& rules);

    private:
        float tokensAt(int tick, SwiftRules const& rules) const;
        int recent(int tick, SwiftRules const& rules) const;
    };

    using PressMeters = std::array<PressMeter, 2>;

    // adds the inputs of one tick, `held` are the buttons before it (bits 0 and 1)
    void noteTick(PressMeters& meters, int tick, uint8_t held, uint8_t buttons, SwiftRules const& rules);
    // True if every swift of the route is within the rules. `freeRuns`: do not check the burst budget, which depends on
    // the orbs touched.
    bool withinSwiftRules(std::vector<uint8_t> const& inputs, SwiftRules const& rules, uint8_t held = 0, bool freeRuns = false);
    // true if `to` has the same swifts as `from` between two ticks, each with the same buttons before it
    bool sameSwifts(std::vector<uint8_t> const& from, std::vector<uint8_t> const& to, int first, int last);

    // one button change, the only form macro files know: a swift is several on the same tick, in order
    struct InputEvent {
        int tick;
        bool down;
        bool p2;
    };
    // appends the changes that a tick's buttons make, in the order the simulator plays them
    void appendTickEvents(std::vector<InputEvent>& out, int tick, uint8_t held, uint8_t buttons);
    std::vector<InputEvent> routeEvents(std::vector<uint8_t> const& inputs, uint8_t held = 0);
    // buttons of one tick from its changes
    uint8_t tickButtons(InputEvent const* events, size_t count, uint8_t held);
    // Buttons of every tick from changes sorted by tick, up to `ticks` (0: up to the last change). `lost` counts the
    // swifts reduced to their last state because the table is full.
    std::vector<uint8_t> routeOf(std::vector<InputEvent> const& events, int ticks = 0, int* lost = nullptr);

    // Swifts worth trying: alternating inputs that start opposite to the held button.
    struct SwiftTable {
        // code[player][held][events - 1], 0 when the process table is full
        std::array<std::array<std::array<uint8_t, 2 * kMaxPressesPerTick + 1>, 2>, 2> code{};

        void fill(int maxPresses);
    };

    // how many presses inside a tick can do something for this player, and whether a sequence that starts and ends
    // around a held button may also end released (rhr)
    struct SwiftUse {
        int presses = 0;
        bool heldToReleased = true;
    };
    SwiftUse swiftUse(Player const& p, bool held, bool clicksCount, bool multiOrb);
    // true if the player touches an orb that can fire several times
    bool touchesMultiOrb(Game& g, Player const& p);

}
