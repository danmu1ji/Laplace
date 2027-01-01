// Self-check of the simulator on platforms where it could not be compared with the game yet: after the mod has played
// a route, the same inputs run through the simulator and every tick is compared with what the real player did. The
// result goes on screen and into path-check/ in the save folder.

#pragma once

#include <Geode/Geode.hpp>

#include <cstdint>
#include <vector>

namespace ap {

    class PathCheck {
    public:
        static PathCheck& get();

        // the mod starts to play an attempt, or the player does (controlled false: nothing to check)
        void onReset(bool controlled);
        // state of the real players before the tick is played
        void onTick(PlayLayer* pl, int step);
        // buttons the mod holds during this tick
        void onInputs(int step, uint8_t buttons);
        // the attempt is over: compares it in the background
        void finish(char const* how);
        void onLayerGone();

    private:
        struct Body {
            float x = 0.f;
            float y = 0.f;
            double yVelocity = 0.0;
            char mode = 'C';
        };
        struct Sample {
            Body p1;
            Body p2;
            bool dual = false;
        };
        struct Job;
        static void compare(Job const& job);

        bool m_on = false;
        std::vector<Sample> m_samples;
        std::vector<uint8_t> m_inputs;
    };

}
