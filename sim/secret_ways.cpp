// Find secret ways: the opposite of the anti-secret-way. The search is free to leave the way of the level and pays for the
// portals it takes, and a finished route is checked for the parts where it left the way, for the creator of the level.

#include "search_internal.hpp"

#include <cmath>
#include <cstdio>

namespace ap::sim {

    SearchOptions secretWayOptions(SearchOptions opt) {
        opt.findSecretWays = true;
        opt.antiSecretWay = false;
        opt.missedPortalCost = 0;
        opt.lateSpeedCost = 0;
        opt.flyExitTries = false;
        opt.flyMissKill = 0;
        opt.outsideMiss = false;
        opt.portalDebt = false;
        opt.bandCost = 0;
        opt.boundCost = 0;
        opt.extentCost = 0;
        opt.emptyCost = 0;
        opt.awayKill = 0;
        opt.awayCost = 0;
        opt.escapeKill = 0;
        opt.escapeCost = 0;
        opt.escapeRoofCost = 0;
        opt.payTolls = false;
        opt.keepLane = false;
        return opt;
    }

    std::vector<SecretWay> findSecretWays(Game const& start, std::vector<uint8_t> const& inputs) {
        std::vector<SecretWay> out;
        if (!start.world || start.world->platformer) return out;
        World const& w = *start.world;
        search_impl::PortalRule rule;
        rule.build(w);
        search_impl::StructureMap structure;
        structure.build(w);
        structure.buildIntent(w);

        int const join = static_cast<int>(1.5 * w.tps);     // ticks back on the way that still belong to the same part
        int const atLeast = static_cast<int>(0.25 * w.tps);  // shorter than that outside is only a wide turn
        auto percent = [&](float x) { return w.length > 0.f ? std::clamp(100.0 * static_cast<double>(x) / static_cast<double>(w.length), 0.0, 100.0) : 0.0; };
        auto note = [&](int tick0, double at0, int tick, double at) -> SecretWay& {
            if (out.empty() || tick0 - out.back().toTick > join) out.push_back({tick0, tick, at0, at, 0, false});
            out.back().toTick = tick;
            out.back().to = std::max(out.back().to, at);
            return out.back();
        };

        Game g = start;
        search_impl::PortalRule::Near before;
        std::vector<int> seen;
        int outSince = -1;
        double outFrom = 0.0;
        for (size_t t = 0; t < inputs.size() && !g.died && !g.completed; ++t) {
            rule.look(g, before);
            stepTick(g, inputs[t]);
            if (g.died || g.completed) break;
            int const tick = static_cast<int>(t);
            double const at = percent(g.p1.x);
            bool const outside = structure.beyondEverything(g.p1) &&
                                 !(g.trig.on && trigMovedGameplayIn(g, g.p1.x - 150.f, g.p1.x + 150.f, g.p1.y - 120.f, g.p1.y + 120.f));
            if (!outside) outSince = -1;
            else if (outSince < 0) {
                outSince = tick;
                outFrom = at;
            }
            if (outside && tick - outSince >= atLeast) note(outSince, outFrom, tick, at).outside = true;
            if (int const i = rule.missed(g, before); i >= 0 && std::find(seen.begin(), seen.end(), i) == seen.end()) {
                seen.push_back(i);
                ++note(tick, at, tick, at).portals;
            }
        }
        return out;
    }

    std::string secretWayText(SecretWay const& way) {
        char text[96];
        std::snprintf(text, sizeof text, way.to - way.from < 0.05 ? "%.1f%%" : "%.1f-%.1f%%", way.from, way.to);
        std::string out = text;
        if (way.portals > 0) out += ": " + std::to_string(way.portals) + (way.portals == 1 ? " portal skipped" : " portals skipped");
        if (way.outside) out += way.portals > 0 ? ", outside the level" : ": outside the level";
        return out;
    }

}
