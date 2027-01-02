// Long search: routes the level offline for hours in the background while the game stays playable.

#pragma once
#include "../sim/thread.hpp"
#include "../sim/campaign.hpp"
#include "../sim/route_path.hpp"

#include <Geode/Geode.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace ap {

    class LongSearch {
    public:
        static LongSearch& get();

        // starts on the open level, from its saved search if there is one; false with `why` when it can't
        bool start(PlayLayer* pl, std::string& why);
        // stops and saves, waits for the search threads
        void stop();
        bool running() const { return m_running.load(); }

        // two short lines for the menu
        std::string statusText() const;
        // one line for the overlay
        std::string shortStatus() const;
        // best route of the running search while its level is open, else null
        sim::RoutePoints routePoints(PlayLayer* pl) const;
        // true if the open level has a saved search at the current TPS
        static bool hasSaved();

    private:
        LongSearch() = default;
        void finish(sim::CampaignResult result, sim::SearchOptions options);

        std::shared_ptr<sim::World> m_world;  // own copy: the game keeps changing the planner's
        sim::Game m_start;
        std::string m_levelName;
        int m_levelId = 0;
        bool m_secretWays = false;

        sim::RoutePath m_route;
        sim::Thread m_thread;
        std::atomic<bool> m_cancel{false};
        std::atomic<bool> m_running{false};

        mutable std::mutex m_mx;
        sim::CampaignStatus m_status;
        std::string m_note;
    };

}
