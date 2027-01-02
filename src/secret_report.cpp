#include "secret_report.hpp"
#include "log.hpp"
#include <Geode/Geode.hpp>
#include <mutex>

namespace ap::secret_report {

    namespace {
        std::mutex s_mx;
        std::string s_last;
        Ghosts s_ghosts;
        std::vector<Toggle> s_route;  // that they part from
        double s_tps = 0.0;
        constexpr size_t kShown = 12;
    }

    std::string check(std::string const& level, sim::Game const& start, std::vector<uint8_t> const& inputs, sim::SearchOptions const& options,
                      std::atomic<bool> const& cancel, std::function<void(int, int)> const& progress) {
        bool whole = true;
        auto const ways = sim::searchSecretWays(start, inputs, options, &cancel, progress, &whole);
        if (cancel.load()) return {};
        std::string text = ways.empty() ? fmt::format("{}: no secret way found.", level)
                                        : fmt::format("{}: {} secret way{}", level, ways.size(), ways.size() == 1 ? "" : "s");
        Log::printf("secret ways: {}", text);
        for (size_t i = 0; i < ways.size(); ++i) {
            std::string const line = sim::secretWayText(ways[i]);
            Log::printf("secret ways: {}", line);
            if (i < kShown) text += "\n" + line;
        }
        if (ways.size() > kShown) text += fmt::format("\nand {} more, see the log", ways.size() - kShown);
        if (!whole) {
            text += "\nThe time limit ended the search early.";
            Log::printf("secret ways: the time limit ended the search early");
        }
        Ghosts ghosts = ways.empty() ? nullptr : std::make_shared<std::vector<sim::SecretGhost> const>(sim::secretGhosts(start, inputs, ways));
        std::vector<Toggle> toggles = togglesOf(inputs);
        double const tps = start.world ? start.world->tps : 0.0;
        {
            std::lock_guard<std::mutex> const lock(s_mx);
            s_last = text;
            s_ghosts = std::move(ghosts);
            s_route = std::move(toggles);
            s_tps = tps;
        }
        return ways.empty() ? std::string(whole ? "Laplace: no secret way found" : "Laplace: no secret way found before the time limit")
                            : fmt::format("Laplace: {} secret way{} found, first at {}", ways.size(), ways.size() == 1 ? "" : "s", sim::secretWayText(ways[0]));
    }

    Ghosts ghostsFor(Macro const& playing) {
        std::lock_guard<std::mutex> const lock(s_mx);
        auto const same = [](Toggle const& a, Toggle const& b) { return a.step == b.step && a.down == b.down && a.p2 == b.p2; };
        if (!s_ghosts || playing.tps != s_tps || !std::equal(playing.toggles.begin(), playing.toggles.end(), s_route.begin(), s_route.end(), same)) return nullptr;
        return s_ghosts;
    }

    std::string last() {
        std::lock_guard<std::mutex> const lock(s_mx);
        return s_last;
    }

}
