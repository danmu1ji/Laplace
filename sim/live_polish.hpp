#pragma once

#include <cstdint>
#include "robust.hpp"
#include "search.hpp"
#include "swift.hpp"

#include <atomic>
#include <functional>
#include <vector>

namespace ap::sim {

    // Live play: stands between the search and the player. The search publishes its route in short pieces; this cleans the
    // clicks of whole blocks of it, ahead of the player, and keeps the route of the search apart so that the search can
    // still go back on it. At the end of every cleaned block both routes are in exactly the same state.
    class LivePolish {
    public:
        LivePolish(Game const& start, SearchOptions const& opt, double tps, int minPressGap, std::atomic<bool> const* cancel);

        // a route published by the search, any length, may go back on the last one
        void publish(std::vector<uint8_t> const& route);
        // the search is over: cleans what is left of `route`, returns the route the player gets
        std::vector<uint8_t> finish(std::vector<uint8_t> const& route);

    private:
        struct Version {
            size_t end;                  // the cleaned route and the one of the search meet there
            std::vector<uint8_t> shown;  // cleaned route up to there
            size_t from;                 // where the next block starts
            Game at;                     // state of the cleaned route there
            size_t changed = SIZE_MAX;   // first input this block changed
        };

        Game const& m_start;
        SearchOptions const& m_opt;
        double m_tps;
        int m_gap;
        SwiftRules m_rules;
        std::atomic<bool> const* m_cancel;
        std::vector<uint8_t> m_route;  // as searched
        std::vector<Version> m_done;

        int ticks(double seconds) const { return std::max(1, static_cast<int>(seconds * m_tps)); }
        int played() const { return m_opt.playedTicks->load() - m_start.tick; }
        void take(std::vector<uint8_t> const& route);
        std::vector<uint8_t> shown() const;
        bool cleanBlock(bool last);
        bool dropDeadly();
        bool withinRules(std::vector<uint8_t> const& route) const;
    };

}
