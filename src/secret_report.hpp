// What the last "Find secret ways" search found.

#pragma once

#include "../sim/search.hpp"
#include <string>
#include <vector>

namespace ap::secret_report {

    // checks a finished route, keeps the result and logs it; from any thread, returns a short text for a notification
    std::string check(std::string const& level, sim::Game const& start, std::vector<uint8_t> const& inputs);

    // the last result with every part, empty without one
    std::string last();

}
