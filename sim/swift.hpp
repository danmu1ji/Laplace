// Limits on the clicks of a route, and bookkeeping of swift inputs (several button inputs inside one tick).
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
    inline constexpr int kStintClicks = 5;  // SwiftRules::maxRate counts from this many clicks on

    // presses of one player (0 or 1) inside a tick, `held` is the button before it
    int pressesInTick(uint8_t buttons, int player, bool held);
    // presses of both players along a route
    int countPresses(std::vector<uint8_t> const& inputs, uint8_t held = 0);

    // The click limits at one tick rate. Nothing the search gives back breaks maxPresses, maxCps or maxRate, however stuck
    // it is: a part that needs more has no route. `on`, burst and perTick are about swifts only.
    struct SwiftRules {
        SwiftRules() = default;
        // maxCps, maxRate 0: no limit
        SwiftRules(SwiftLimits const& limits, double tps, int maxCps, double maxRate = 0.0);

        bool on = false;
        int maxPresses = 1;
        float burst = 0.f;
        float perTick = 0.f;
        int spacing = 1;      // ticks between two swifts, 1/240 s
        int maxCps = 0;              // clicks of a player in any second
        double ticksPerClick = 0.0;  // from maxRate: n clicks in a row take at least n - 1 times that, for n >= kStintClicks
        int secondTicks = 240;
    };

    // The clicks of one player over the last second, each with its tick.
    struct PressMeter {
        static constexpr int kMost = 64;  // clicks remembered, more than any limit that can be set

        float tokens = -1.f;  // swifts left, below 0: never used
        int tokenTick = 0;
        int lastSwift = -1000000;
        int newest = -1000000;       // tick of the last click
        uint8_t head = 0;            // its place in `when`, older ones before it
        uint8_t count = 0;
        std::array<uint16_t, kMost> when;  // ticks, the low 16 bits

        // freeRun: on a multi-activate orb, which fires again on every tick with a new press. Swifts may then follow each
        // other without the burst budget, the other limits stay.
        bool allows(int tick, int presses, bool swift, SwiftRules const& rules, bool freeRun = false) const;
        void note(int tick, int presses, bool swift, SwiftRules const& rules);
        // how much of the click limit is used up and for how long: for each click of the last second, the ticks until it
        // no longer counts
        int debt(int tick, SwiftRules const& rules) const;
        // true if whatever may follow `other` may follow this one as well (swift budget aside)
        bool asFreeAs(PressMeter const& other, int tick, SwiftRules const& rules) const;

    private:
        float tokensAt(int tick, SwiftRules const& rules) const;
        // ticks since the click `i` clicks before the last one
        int age(int tick, int i) const {
            return tick - newest + static_cast<uint16_t>(static_cast<uint16_t>(newest) - when[static_cast<size_t>((head - i) & (kMost - 1))]);
        }
    };

    using PressMeters = std::array<PressMeter, 2>;

    // adds the inputs of one tick, `held` are the buttons before it (bits 0 and 1)
    void noteTick(PressMeters& meters, int tick, uint8_t held, uint8_t buttons, SwiftRules const& rules);
    // How many ticks of the route are within the rules, all of them when it breaks none. `freeRuns`: do not check the
    // burst budget, which depends on the orbs touched. `before`: the clicks played before it, `tick`: its first tick.
    size_t ticksWithinRules(std::vector<uint8_t> const& inputs, SwiftRules const& rules, uint8_t held = 0, bool freeRuns = false,
                            PressMeters before = {}, int tick = 0);
    bool withinClickRules(std::vector<uint8_t> const& inputs, SwiftRules const& rules, uint8_t held = 0, bool freeRuns = false);
    // the meters at the end of a route that ends at `tick`
    PressMeters metersAfter(std::vector<uint8_t> const& inputs, SwiftRules const& rules, int tick, uint8_t held = 0);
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
    // multiPresses: from multiOrbPresses
    SwiftUse swiftUse(Player const& p, bool held, bool clicksCount, int multiPresses);
    // presses in a tick that an orb which can fire several times is worth to the player, 0 when none is touched
    int multiOrbPresses(Game& g, Player const& p);

    // Calls add(buttons) for each swift worth trying at a state and within the rules. `twoButtons`: each player has a
    // button; ready(player, multiOrb): may this player press now at all?
    template <class Ready, class Add>
    void offerSwifts(Game& game, bool twoButtons, bool clicksCount, SwiftTable const& table, SwiftRules const& rules,
                     PressMeters const& meters, int tick, Ready&& ready, Add&& add) {
        if (game.p1Btn != game.p1.holdingJump) return;
        for (int player = 0; player < (twoButtons ? 2 : 1); ++player) {
            bool const held = player == 0 ? game.p1Btn : game.p2Btn;
            bool const both = game.isDualMode && !twoButtons;
            int multiPresses = multiOrbPresses(game, player == 0 ? game.p1 : game.p2);
            if (both) multiPresses = std::max(multiPresses, multiOrbPresses(game, game.p2));
            bool const multiOrb = multiPresses > 0;
            if (!ready(player, multiOrb)) continue;
            SwiftUse use = swiftUse(player == 0 ? game.p1 : game.p2, held, clicksCount, multiPresses);
            if (both) {
                SwiftUse const other = swiftUse(game.p2, held, clicksCount, multiPresses);
                if (other.presses > use.presses) use.presses = other.presses;
                use.heldToReleased |= other.heldToReleased;
            }
            PressMeter const& meter = meters[static_cast<size_t>(player)];
            uint8_t const otherHeld = twoButtons ? (player == 0 ? game.p2Btn : game.p1Btn) : 0;
            PressMeter const& otherMeter = meters[static_cast<size_t>(1 - player)];
            for (int presses = 1; presses <= std::min(use.presses, rules.maxPresses); ++presses) {
                if (!meter.allows(tick, presses, true, rules, multiOrb)) break;
                for (int endHeld = 0; endHeld < 2; ++endHeld) {
                    // released before: one press ending held is a plain press
                    if (held ? (!endHeld && !use.heldToReleased) : (endHeld && presses == 1)) continue;
                    int const events = 2 * presses + (held ? 1 - endHeld : -endHeld);
                    uint8_t const code = table.code[static_cast<size_t>(player)][held ? 1 : 0][static_cast<size_t>(events - 1)];
                    if (code == 0) continue;
                    for (uint8_t other = 0; other < (twoButtons ? 2 : 1); ++other) {
                        if (other && !otherHeld && !otherMeter.allows(tick, 1, false, rules)) continue;
                        int const buttons = player == 0 ? endHeld | (other << 1) : (endHeld << 1) | other;
                        add(static_cast<uint8_t>(code | buttons));
                    }
                }
            }
        }
    }

}
