// Positions along a route, for the line drawn in the level while a search runs.
#pragma once
#include "gd.hpp"
#include "thread.hpp"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace ap::sim {

    struct RoutePoint {
        float x = 0.f;
        float y = 0.f;
    };
    using RoutePoints = std::shared_ptr<std::vector<RoutePoint> const>;

    // Replays routes on its own thread, so that the search does not wait for it. Every route is replayed from where it
    // leaves the one before.
    class RoutePath {
    public:
        RoutePath() = default;
        ~RoutePath() { stop(); }
        RoutePath(RoutePath const&) = delete;
        RoutePath& operator=(RoutePath const&) = delete;

        // forgets the old route and gets ready for routes from this state; its world must stay unchanged until stop()
        void start(Game const& from, std::function<void()> threadInit = {});
        // the route to draw next, from any thread; one that waits is replaced
        void show(std::vector<uint8_t> inputs);
        // ends the thread and replays this route before it returns
        void finish(Game const& from, std::vector<uint8_t> const& inputs);
        // ends the thread, the points stay
        void stop();
        void clear();
        void set(RoutePoints points);
        // about 120 points per second of level, null without a route; a new pointer each time they change
        RoutePoints points() const;

    private:
        void reset(Game const& from);
        void trace(std::vector<uint8_t> const& inputs);

        Thread m_thread;
        mutable std::mutex m_mx;
        std::condition_variable m_wake;
        bool m_quit = false;
        bool m_new = false;
        std::vector<uint8_t> m_next;
        RoutePoints m_points;

        // of the thread that traces
        std::vector<std::pair<size_t, Game>> m_saved;  // the first is the start
        std::vector<uint8_t> m_inputs;
        std::vector<RoutePoint> m_line;
        size_t m_stride = 2;
        size_t m_saveTicks = 2400;
    };

}
