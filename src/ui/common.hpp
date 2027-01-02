// Pieces shared by the menus: the window base class, buttons, labels, and the texts of the (i) buttons.

#pragma once

#include <Geode/Geode.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextArea.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace ap::ui {

    inline constexpr cocos2d::ccColor4B kWhite{255, 255, 255, 255};
    inline constexpr cocos2d::ccColor4B kGray{200, 200, 200, 255};
    inline constexpr cocos2d::ccColor4B kRed{255, 120, 120, 255};

    class Window : public geode::Popup {
    protected:
        bool initWindow(float width, float height, char const* title);
        void forget();
        ~Window() override;

    public:
        // shows the current key names again, after the keys changed
        virtual void refreshKeys() {}
        // syncs menu checkboxes after settings changed in another popup
        virtual void refreshSettings() {}
        void onClose(cocos2d::CCObject* sender) override;
    };

    // open windows, the top one last
    std::vector<Window*>& windows();
    void closeAll();
    void pauseLevel();
    // closes the menu and lets the level run on, also when it was paused before the menu opened
    void closeAndResume();

    ButtonSprite* buttonSprite(char const* text, char const* background = "GJ_button_01.png", float scale = .8f);
    geode::SimpleTextArea* textArea(std::string const& text, float scale, float width, cocos2d::ccColor4B color = kWhite);
    cocos2d::CCLabelBMFont* label(std::string const& text, float scale, cocos2d::ccColor3B color = {255, 255, 255});
    cocos2d::extension::CCScale9Sprite* panel(float width, float height, GLubyte opacity = 70);

    std::filesystem::path macrosDir();
    // macros in the save folder, newest first
    std::vector<std::filesystem::path> macroFiles();
    std::string macroDisplayName(std::filesystem::path const& path);
    std::string currentMacroText();

    void showAntiSecretInfo();
    void showFindSecretInfo();
    void showSwiftInfo();
    void showClickLimitsInfo();
    void showLongSearchInfo();

}
