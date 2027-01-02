#include "secret_report.hpp"
#include "log.hpp"
#include <Geode/Geode.hpp>
#include <mutex>

namespace ap::secret_report {

    namespace {
        std::mutex s_mx;
        std::string s_last;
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
        {
            std::lock_guard<std::mutex> const lock(s_mx);
            s_last = text;
        }
        return ways.empty() ? std::string(whole ? "Laplace: no secret way found" : "Laplace: no secret way found before the time limit")
                            : fmt::format("Laplace: {} secret way{} found, first at {}", ways.size(), ways.size() == 1 ? "" : "s", sim::secretWayText(ways[0]));
    }

    std::string last() {
        std::lock_guard<std::mutex> const lock(s_mx);
        return s_last;
    }

}
