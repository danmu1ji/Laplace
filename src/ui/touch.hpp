// Menu for phones: the floating button in the level, its entry in the pause menu, and windows with large buttons.

#pragma once

#include <Geode/Geode.hpp>

namespace ap::ui {

    // opens the phone version of the menu
    void showTouchMenu();
    // puts the floating button into the level (does nothing on a computer)
    void addFloatingButton(PlayLayer* pl);

}
