// Positions along a route: replays from the last state shared with the route before.

#include "route_path.hpp"

#include <algorithm>
#include <cmath>

namespace ap::sim {

    void RoutePath::reset(Game const& from) {
        double const tps = from.world->tps;
        m_stride = static_cast<size_t>(std::max(1L, std::lround(tps / 120.0)));
        m_saveTicks = m_stride * 1200;
        m_saved.clear();
        m_saved.emplace_back(0, from);
        m_inputs.clear();
        m_line.assign(1, {from.p1.x, from.p1.y});
    }

    void RoutePath::start(Game const& from, std::function<void()> threadInit) {
        clear();
        reset(from);
        m_thread = Thread([this, threadInit = std::move(threadInit)] {
            if (threadInit) threadInit();
            std::vector<uint8_t> inputs;
            while (true) {
                {
                    std::unique_lock<std::mutex> lock(m_mx);
                    m_wake.wait(lock, [this] { return m_quit || m_new; });
                    if (m_quit) return;
                    inputs.swap(m_next);
                    m_new = false;
                }
                trace(inputs);
            }
        });
    }

    void RoutePath::show(std::vector<uint8_t> inputs) {
        {
            std::lock_guard<std::mutex> const lock(m_mx);
            m_next = std::move(inputs);
            m_new = true;
        }
        m_wake.notify_all();
    }

    void RoutePath::finish(Game const& from, std::vector<uint8_t> const& inputs) {
        stop();
        reset(from);
        trace(inputs);
        m_saved.clear();
    }

    void RoutePath::stop() {
        {
            std::lock_guard<std::mutex> const lock(m_mx);
            m_quit = true;
        }
        m_wake.notify_all();
        if (m_thread.joinable()) m_thread.join();
        m_saved.clear();
        std::lock_guard<std::mutex> const lock(m_mx);
        m_quit = false;
        m_new = false;
    }

    void RoutePath::clear() {
        stop();
        set(nullptr);
    }

    void RoutePath::set(RoutePoints points) {
        std::lock_guard<std::mutex> const lock(m_mx);
        m_points = std::move(points);
    }

    RoutePoints RoutePath::points() const {
        std::lock_guard<std::mutex> const lock(m_mx);
        return m_points;
    }

    void RoutePath::trace(std::vector<uint8_t> const& inputs) {
        size_t const n = std::min(inputs.size(), m_inputs.size());
        size_t const same = static_cast<size_t>(std::mismatch(inputs.begin(), inputs.begin() + static_cast<long>(n), m_inputs.begin()).first - inputs.begin());
        while (m_saved.size() > 1 && m_saved.back().first > same) m_saved.pop_back();
        size_t t = m_saved.back().first;
        Game g = m_saved.back().second;
        m_line.resize(t / m_stride + 1);
        while (t < inputs.size() && !g.completed) {
            if ((t & 255) == 0) {
                std::lock_guard<std::mutex> const lock(m_mx);
                if (m_quit) return;
            }
            stepTick(g, inputs[t]);
            if (g.died) break;
            ++t;
            if (t % m_stride == 0) m_line.push_back({g.p1.x, g.p1.y});
            if (t % m_saveTicks == 0) m_saved.emplace_back(t, g);
        }
        m_inputs.assign(inputs.begin(), inputs.begin() + static_cast<long>(t));
        set(std::make_shared<std::vector<RoutePoint> const>(m_line));
    }

}
