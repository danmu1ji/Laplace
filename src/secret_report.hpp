// What the last "Find secret ways" search found.

#pragma once

#include "../sim/search.hpp"
#include "macro.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ap::secret_report {

    // looks for the secret ways next to a finished route, keeps the result and logs it; from any thread, returns a short
    // text for a notification, empty when it was canceled
    std::string check(std::string const& level, sim::Game const& start, std::vector<uint8_t> const& inputs, sim::SearchOptions const& options,
                      std::atomic<bool> const& cancel, std::function<void(int, int)> const& progress);

    // the ways of the last result as ghosts, null unless this macro plays the route they were found next to
    using Ghosts = std::shared_ptr<std::vector<sim::SecretGhost> const>;
    Ghosts ghostsFor(Macro const& playing);

    // the last result with every part, empty without one
    std::string last();

}
