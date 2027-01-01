#include "live_polish.hpp"
#include "search_internal.hpp"

#include <algorithm>

namespace ap::sim {
    namespace {
        constexpr double kBlock = 3.0;    // seconds of route cleaned at a time
        constexpr double kOverlap = 1.3;  // seconds of the block before that are looked at again
        constexpr double kAhead = 0.25;   // never touch what plays this soon
    }

    LivePolish::LivePolish(Game const& start, SearchOptions const& opt, double tps, int minPressGap,
                           std::atomic<bool> const* cancel)
            : m_start(start), m_opt(opt), m_tps(tps), m_gap(minPressGap), m_rules(swiftRulesOf(opt, tps)), m_cancel(cancel) {}

    // The cleaned route keeps the click limits, and it leaves at least as many clicks as the searched one at its end:
    // whatever the search adds then fits as well.
    bool LivePolish::withinRules(std::vector<uint8_t> const& route) const {
        int const from = m_start.tick;
        uint8_t const held = heldButtons(m_start);
        PressMeters const before = metersAfter(m_opt.priorInputs, m_rules, from);
        if (ticksWithinRules(route, m_rules, held, true, before, from) < route.size()) return false;
        auto const after = [&](std::vector<uint8_t> all) {
            all.insert(all.begin(), m_opt.priorInputs.begin(), m_opt.priorInputs.end());
            return metersAfter(all, m_rules, from + static_cast<int>(route.size()));
        };
        PressMeters const mine = after(route);
        PressMeters const searched = after({m_route.begin(), m_route.begin() + static_cast<long>(route.size())});
        int const end = from + static_cast<int>(route.size());
        return mine[0].asFreeAs(searched[0], end, m_rules) && mine[1].asFreeAs(searched[1], end, m_rules);
    }

    // the new route of the search; cleaned blocks past the point where it changed are dropped
    void LivePolish::take(std::vector<uint8_t> const& route) {
        size_t const both = std::min(route.size(), m_route.size());
        size_t const same = static_cast<size_t>(
                std::mismatch(route.begin(), route.begin() + static_cast<long>(both), m_route.begin()).first - route.begin());
        while (!m_done.empty() && m_done.back().end > same) m_done.pop_back();
        m_route = route;
    }

    std::vector<uint8_t> LivePolish::shown() const {
        if (m_done.empty()) return m_route;
        std::vector<uint8_t> out = m_done.back().shown;
        out.insert(out.end(), m_route.begin() + static_cast<long>(m_done.back().end), m_route.end());
        return out;
    }

    // cleans the next block if the route is long enough for one, or up to its end if it is the `last`
    bool LivePolish::cleanBlock(bool last) {
        size_t const done = m_done.empty() ? 0 : m_done.back().end;
        size_t end = done + static_cast<size_t>(ticks(kBlock));
        if (end > m_route.size() || (last && end + static_cast<size_t>(ticks(kBlock) / 2) > m_route.size())) {
            if (!last || done >= m_route.size()) return false;
            end = m_route.size();
        }
        size_t const from = m_done.empty() ? 0 : m_done.back().from;
        Game const& at = m_done.empty() ? m_start : m_done.back().at;
        std::vector<uint8_t> route = shown();
        route.resize(end);

        // the player goes on meanwhile: stay clear of what it reaches
        int const playedBefore = played();
        double const lead = (static_cast<double>(end) - playedBefore) / m_tps;
        double const seconds = std::clamp(lead * 0.1, 0.0, 1.5);
        int const first = playedBefore + ticks(kAhead + 2.0 * seconds) - static_cast<int>(from);
        std::vector<uint8_t> block(route.begin() + static_cast<long>(from), route.end());
        size_t changed = SIZE_MAX;
        if (first < static_cast<int>(block.size()) && seconds > 0.0) {
            std::vector<uint8_t> const before = block;
            polishChunk(at, block, std::max(0, first), m_opt.preferFewInputs, m_opt.centerClicks || m_opt.humanClicks, m_gap,
                        m_tps, seconds, m_cancel);
            std::copy(block.begin(), block.end(), route.begin() + static_cast<long>(from));
            if (!withinRules(route)) block = before;
            long const change = std::mismatch(block.begin(), block.end(), before.begin()).first - block.begin();
            if (change < static_cast<long>(block.size())) {
                if (played() + 2 >= static_cast<int>(from) + change)
                    block = before;
                else
                    changed = from + static_cast<size_t>(change);
            }
        }
        std::copy(block.begin(), block.end(), route.begin() + static_cast<long>(from));

        size_t const next = std::max(from, end - std::min(end, static_cast<size_t>(ticks(kOverlap))));
        Game g = at;
        for (size_t t = from; t < next && !g.died && !g.completed; ++t) stepTick(g, route[t]);
        m_done.push_back({end, std::move(route), next, std::move(g), changed});
        return true;
    }

    // a cleaned block that kills the newer part of the route goes back to what the search found, unless it is played already
    bool LivePolish::dropDeadly() {
        bool dropped = false;
        while (!m_done.empty()) {
            Game g = m_done.back().at;
            std::vector<uint8_t> const route = shown();
            for (size_t t = m_done.back().from; t < route.size() && !g.died && !g.completed; ++t) stepTick(g, route[t]);
            if (!g.died || m_done.back().changed <= static_cast<size_t>(std::max(0, played() + ticks(kAhead)))) break;
            m_done.pop_back();
            dropped = true;
        }
        return dropped;
    }

    void LivePolish::publish(std::vector<uint8_t> const& route) {
        take(route);
        dropDeadly();
        m_opt.onPrefix(shown());
        bool cleaned = false;
        // one block for each piece keeps up with the search; what is left waits for the end
        for (int k = 0; k < 2 && !(m_cancel && m_cancel->load()) && cleanBlock(false); ++k) cleaned = true;
        if (!cleaned) return;
        dropDeadly();
        m_opt.onPrefix(shown());
    }

    std::vector<uint8_t> LivePolish::finish(std::vector<uint8_t> const& route) {
        take(route);
        dropDeadly();
        while (!(m_cancel && m_cancel->load()) && cleanBlock(true)) {
            if (dropDeadly()) break;
            m_opt.onPrefix(shown());
        }
        return shown();
    }

}
