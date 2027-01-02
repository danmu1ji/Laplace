// Players that show the secret ways while the route they leave is played. Only pictures: they touch nothing in the level.

#pragma once

#include "secret_report.hpp"

#include <Geode/Geode.hpp>

namespace ap {

    class GhostView {
    public:
        // every frame; `tick`: the last one the played route has done. Null or a tick before all of them hides everything.
        static void show(PlayLayer* pl, secret_report::Ghosts const& ghosts, int tick);
        // forgets the nodes, the level deletes them
        static void detach();
    };

}
