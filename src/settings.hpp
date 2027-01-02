// Declaration of the mod settings and the actions bound to keys.

#pragma once

#include <Geode/Geode.hpp>

#include <algorithm>
#include <cmath>
#include <string>

namespace ap {

    struct Settings {
        // click limits of each player, never exceeded; the defaults are those of the Impossible Levels List
        int maxCps = 16;
        int maxStintRate = 48;  // of 5 clicks or more in a row, per second
        int beamWidth = 150;
        int timeLimit = 0;

        bool tpsBypass = false;
        double tpsValue = 240.0;
        bool centerClicks = false;
        bool humanClicks = false;
        bool antiSecretWay = true;
        bool findSecretWays = false;  // never together with antiSecretWay
        bool swiftClicks = true;
        int maxPressesPerTick = 3;

        bool safeMode = true;
        bool autoReset = false;
        bool saveOnDeath = false;

        bool fastSearch = false;
        bool overlay = true;
        bool showStatus = true;
        int statusCorner = 0;

        // the game thread's own; a search thread takes a copy with snapshot()
        static Settings& get();
        static Settings snapshot();
        void reload();

        double configuredTps() const;
        double effectiveTps() const;

        // ticks between two presses the search prefers at the active TPS (exact 240 / maxCps at 240 TPS)
        int minGapTicks() const {
            if (maxCps <= 0) return 1;
            double const tps = effectiveTps();
            if (tps == 240.0) return std::max(1, 240 / maxCps);
            return std::max(1, static_cast<int>(std::llround(tps / static_cast<double>(maxCps))));
        }

    private:
        void read();
    };

    inline constexpr char const* kStatusCorners[] = {"Top left", "Top right", "Bottom left", "Bottom right"};

    enum class Action { Menu, Live, Edit, Offline, Play, Export, Record, Count };
    char const* actionSettingKey(Action a);
    char const* actionLabel(Action a);
    // the key of an action, or the name of its button on a phone
    std::string keyName(Action a);
    // same for stopping it
    std::string stopName(Action a);
    void refreshKeyNames();

    void resetSettingsToDefaults();
    void resetKeysToDefaults();

}
