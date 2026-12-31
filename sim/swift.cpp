// Limits and bookkeeping of swift inputs (several button inputs inside one tick).

#include "swift.hpp"

#include <string>

namespace ap::sim {

    int pressesInTick(uint8_t buttons, int player, bool held) {
        int presses = 0;
        if (SwiftSeq const* swift = swiftOf(buttons))
            for (char c : player == 0 ? swift->p1 : swift->p2) {
                bool const down = c == 'h';
                if (down && !held) ++presses;
                held = down;
            }
        if (((buttons >> player) & 1) && !held) ++presses;
        return presses;
    }

    int countPresses(std::vector<uint8_t> const& inputs, uint8_t held) {
        int presses = 0;
        for (uint8_t buttons : inputs) {
            for (int player = 0; player < 2; ++player) presses += pressesInTick(buttons, player, (held >> player) & 1);
            held = buttons & 3;
        }
        return presses;
    }

    SwiftRules::SwiftRules(SwiftLimits const& limits, double tps, int maxCpsSet)
        : on(limits.on), maxPresses(std::clamp(limits.maxPressesPerTick, 1, kMaxPressesPerTick)),
          burst(static_cast<float>(std::max(1, limits.burst))),
          perTick(static_cast<float>(std::max(0.0, limits.perSecond) / tps)),
          spacing(std::max(1, static_cast<int>(std::lround(tps / 240.0)))), maxCps(maxCpsSet),
          bucketTicks(std::max(1, static_cast<int>(std::ceil(tps / (PressMeter::kBuckets - 1))))),
          secondTicks(std::max(1, static_cast<int>(std::ceil(tps)))) {}

    float PressMeter::tokensAt(int tick, SwiftRules const& rules) const {
        if (tokens < 0.f) return rules.burst;
        return std::min(rules.burst, tokens + static_cast<float>(tick - tokenTick) * rules.perTick);
    }

    int PressMeter::recent(int tick, SwiftRules const& rules) const {
        int const age = tick / rules.bucketTicks - bucket;
        int sum = 0;
        for (int i = 0; i + age < kBuckets; ++i) sum += counts[static_cast<size_t>(i)];
        return sum;
    }

    bool PressMeter::allows(int tick, int presses, bool swift, SwiftRules const& rules, bool freeRun) const {
        if (swift) {
            if (!rules.on || presses > rules.maxPresses) return false;
            if (!freeRun && (tick - lastSwift < rules.spacing || tokensAt(tick, rules) < 1.f)) return false;
        } else if (tick - lastSwift > rules.secondTicks) {
            return true;
        }
        return presses == 0 || rules.maxCps <= 0 || recent(tick, rules) + presses <= rules.maxCps;
    }

    void PressMeter::note(int tick, int presses, bool swift, SwiftRules const& rules) {
        if (swift) {
            tokens = std::max(0.f, tokensAt(tick, rules) - 1.f);
            tokenTick = tick;
            lastSwift = tick;
        }
        if (presses <= 0) return;
        int const now = tick / rules.bucketTicks;
        int const age = std::clamp(now - bucket, 0, kBuckets);
        if (age > 0) {
            for (int i = kBuckets - 1; i >= 0; --i)
                counts[static_cast<size_t>(i)] = i >= age ? counts[static_cast<size_t>(i - age)] : uint8_t{0};
            bucket = now;
        }
        counts[0] = static_cast<uint8_t>(std::min(255, counts[0] + presses));
    }

    void noteTick(PressMeters& meters, int tick, uint8_t held, uint8_t buttons, SwiftRules const& rules) {
        SwiftSeq const* const swift = swiftOf(buttons);
        if (!swift && !(buttons & 3 & ~held)) return;
        for (int player = 0; player < 2; ++player)
            meters[static_cast<size_t>(player)].note(tick, pressesInTick(buttons, player, (held >> player) & 1),
                                                     swift && !(player == 0 ? swift->p1 : swift->p2).empty(), rules);
    }

    bool withinSwiftRules(std::vector<uint8_t> const& inputs, SwiftRules const& rules, uint8_t held, bool freeRuns) {
        PressMeters meters;
        for (size_t i = 0; i < inputs.size(); ++i) {
            int const tick = static_cast<int>(i);
            uint8_t const buttons = inputs[i];
            SwiftSeq const* const swift = swiftOf(buttons);
            if (swift || (buttons & 3 & ~held))
                for (int player = 0; player < 2; ++player)
                    if (!meters[static_cast<size_t>(player)].allows(
                                tick, pressesInTick(buttons, player, (held >> player) & 1),
                                swift && !(player == 0 ? swift->p1 : swift->p2).empty(), rules, freeRuns))
                        return false;
            noteTick(meters, tick, held, buttons, rules);
            held = buttons & 3;
        }
        return true;
    }

    bool sameSwifts(std::vector<uint8_t> const& from, std::vector<uint8_t> const& to, int first, int last) {
        last = std::min(last, static_cast<int>(std::min(from.size(), to.size())) - 1);
        for (int t = std::max(0, first); t <= last; ++t) {
            size_t const i = static_cast<size_t>(t);
            if (((from[i] | to[i]) >> 2) == 0) continue;
            if (from[i] != to[i] || (t > 0 && ((from[i - 1] ^ to[i - 1]) & 3))) return false;
        }
        return true;
    }

    void appendTickEvents(std::vector<InputEvent>& out, int tick, uint8_t held, uint8_t buttons) {
        SwiftSeq const* const swift = swiftOf(buttons);
        for (int player = 0; player < 2; ++player) {
            bool down = ((held >> player) & 1) != 0;
            if (swift)
                for (char c : player == 0 ? swift->p1 : swift->p2) out.push_back({tick, down = c == 'h', player == 1});
            bool const end = ((buttons >> player) & 1) != 0;
            if (end != down) out.push_back({tick, end, player == 1});
        }
    }

    std::vector<InputEvent> routeEvents(std::vector<uint8_t> const& inputs, uint8_t held) {
        std::vector<InputEvent> out;
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (inputs[i] != held) appendTickEvents(out, static_cast<int>(i), held, inputs[i]);
            held = inputs[i] & 3;
        }
        return out;
    }

    uint8_t tickButtons(InputEvent const* events, size_t count, uint8_t held) {
        std::string seq[2];
        for (size_t i = 0; i < count; ++i) {
            uint8_t const bit = events[i].p2 ? 2 : 1;
            held = static_cast<uint8_t>(events[i].down ? (held | bit) : (held & ~bit));
            seq[events[i].p2 ? 1 : 0] += events[i].down ? 'h' : 'r';
        }
        for (std::string& s : seq)
            if (s.size() < 2) s.clear();
        return static_cast<uint8_t>(held | swiftCode(seq[0], seq[1]));
    }

    std::vector<uint8_t> routeOf(std::vector<InputEvent> const& events, int ticks, int* lost) {
        std::vector<uint8_t> out;
        uint8_t held = 0;
        for (size_t i = 0; i < events.size();) {
            int const tick = events[i].tick;
            size_t end = i;
            while (end < events.size() && events[end].tick == tick) ++end;
            if (ticks > 0 && tick >= ticks) break;
            if (tick >= 0) {
                out.resize(std::max(out.size(), static_cast<size_t>(tick)), held);
                uint8_t const buttons = tickButtons(events.data() + i, end - i, held);
                size_t perPlayer[2] = {0, 0};
                for (size_t k = i; k < end; ++k) ++perPlayer[events[k].p2 ? 1 : 0];
                if (lost && buttons <= 3 && std::max(perPlayer[0], perPlayer[1]) > 1) ++*lost;
                out.push_back(buttons);
                held = buttons & 3;
            }
            i = end;
        }
        if (ticks > 0) out.resize(static_cast<size_t>(ticks), held);
        return out;
    }

    void SwiftTable::fill(int maxPresses) {
        for (int held = 0; held < 2; ++held)
            for (int events = held ? 1 : 2; events <= 2 * maxPresses + held; ++events) {
                std::string seq;
                for (int i = 0; i < events; ++i) seq += ((i & 1) != 0) == (held != 0) ? 'h' : 'r';
                size_t const h = static_cast<size_t>(held);
                size_t const e = static_cast<size_t>(events - 1);
                code[0][h][e] = swiftCode(seq, "");
                code[1][h][e] = swiftCode("", seq);
            }
    }

    // The orb fires in a press, and again in the collision pass after a later press when the button ends held (hrh). On
    // the ground a drop, custom or dash orb leaves the player there, so the second press jumps and a third is needed.
    int multiOrbPresses(Game& g, Player const& p) {
        bool const ground = p.isOnGround && !(p.isShip || p.isBird || p.isDart || p.isSwing);
        int most = 0;
        for (int uid : p.touchingRings)
            if (GObj const orb = g.objByUid(uid); orb && orb.o->multiActivate) {
                int const type = orb.getType();
                most = std::max(most, ground && (type == DropRing || type == CustomRing || type == DashRing) ? 3 : 2);
            }
        return most;
    }

    // Useful presses are bounded by the orbs touched, plus one for a jump from the ground or a restarted dash. The
    // flap of a UFO and the flip of a swing run once a tick from the final state: only a release before it helps.
    SwiftUse swiftUse(Player const& p, bool held, bool clicksCount, int multiPresses) {
        SwiftUse use;
        if (p.controlsDisabled || p.isLocked || p.isDead) return use;
        bool const fly = p.isShip || p.isBird || p.isDart || p.isSwing;
        bool const ground = !fly && p.isOnGround;
        use.presses = static_cast<int>(p.touchingRings.size()) + (ground ? 1 : 0);
        use.presses = std::max(use.presses, multiPresses);
        if (use.presses == 0 && held && p.isDashing) use.presses = 1;
        if (use.presses == 0 && (clicksCount || (held && (p.isBird || p.isSwing)))) {
            use.presses = 1;
            use.heldToReleased = false;
        }
        return use;
    }

}
