// Pieces shared by the menus: see common.hpp.

#include "common.hpp"

#include "../paths.hpp"
#include "../secret_report.hpp"
#include "../simplanner.hpp"

#include <algorithm>

using namespace geode::prelude;

namespace ap::ui {

    namespace {
        std::vector<Window*> s_windows;
        bool s_pausedByMenu = false;

        // presses resume on the pause layer
        void resumeLevel() {
            auto* pl = PlayLayer::get();
            if (!pl || !pl->m_isPaused) return;
            if (auto* scene = CCDirector::sharedDirector()->getRunningScene()) {
                for (auto* child : CCArrayExt<CCNode*>(scene->getChildren())) {
                    if (auto* pause = typeinfo_cast<PauseLayer*>(child)) {
                        pause->onResume(nullptr);
                        return;
                    }
                }
            }
        }
    }

    // popup with a title, added to the open windows
    bool Window::initWindow(float width, float height, char const* title) {
        if (!Popup::init(width, height)) return false;
        this->setTitle(title);
        s_windows.push_back(this);
        return true;
    }

    void Window::forget() { s_windows.erase(std::remove(s_windows.begin(), s_windows.end(), this), s_windows.end()); }

    Window::~Window() { forget(); }

    // resumes the level after the last window if the menu paused it
    void Window::onClose(CCObject* sender) {
        forget();
        Popup::onClose(sender);
        if (s_windows.empty() && s_pausedByMenu) {
            s_pausedByMenu = false;
            geode::queueInMainThread([] { resumeLevel(); });
        }
    }

    std::vector<Window*>& windows() { return s_windows; }

    void closeAndResume() {
        s_pausedByMenu = true;
        closeAll();
    }

    // closes every window, top first (on a copy, onClose edits the list)
    void closeAll() {
        auto copy = s_windows;
        for (auto it = copy.rbegin(); it != copy.rend(); ++it) (*it)->onClose(nullptr);
    }

    // button sprite with a text in the game's style
    ButtonSprite* buttonSprite(char const* text, char const* background, float scale) {
        auto* sprite = ButtonSprite::create(text, "goldFont.fnt", background, .8f);
        sprite->setScale(scale);
        return sprite;
    }

    // centered chatFont text
    SimpleTextArea* textArea(std::string const& text, float scale, float width, ccColor4B color) {
        auto* area = SimpleTextArea::create(text, "chatFont.fnt", scale, width);
        area->setAlignment(kCCTextAlignmentCenter);
        area->setAnchorPoint({.5f, .5f});
        area->setColor(color);
        return area;
    }

    // bigFont label
    CCLabelBMFont* label(std::string const& text, float scale, ccColor3B color) {
        auto* result = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        result->setScale(scale);
        result->setColor(color);
        return result;
    }

    // pauses the level under the menu
    void pauseLevel() {
        auto* pl = PlayLayer::get();
        if (!pl || pl->m_isPaused || pl->m_hasCompletedLevel || pl->m_levelEndAnimationStarted) return;
        pl->pauseGame(false);
        s_pausedByMenu = true;
    }

    // macros folder in the save dir
    std::filesystem::path macrosDir() { return ap::saveDir() / "macros"; }

    // what the Anti-secret-way checkbox does, shown by its (i) button
    void showAntiSecretInfo() {
        FLAlertLayer::create(
            nullptr, "Anti-secret-way",
            "Makes the bot follow the level as the creator meant it:\n"
            "- <cy>takes every speed and game mode portal</c>\n"
            "- <cy>flies between two saws</c>, not around them, unless there is clearly more room around\n"
            "- <cy>never squeezes through a row of spikes</c>\n"
            "- in two player parts, <cy>one player in each path</c> when there are two\n\n"
            "In two player parts, flying past a portal of your path <cr>counts as dead</c>, unless it would change nothing. The rest is "
            "<co>relaxed</c> where the bot is stuck.",
            "OK", nullptr, 360.f)->show();
    }

    // what the Find secret ways checkbox does and what the last search found, shown by its (i) button
    void showFindSecretInfo() {
        std::string const last = secret_report::last();
        FLAlertLayer::create(
            nullptr, "Find secret ways",
            "For level creators: once the bot has a route, it tries other clicks all along it and lists where the player can "
            "<cy>skip portals</c> or <cy>fly outside of the level</c> and still get back.\n\n"
            "Takes the place of <cy>Anti-secret-way</c>. Finding nothing is <co>no proof</c> that there is no secret way.\n\n" +
                (last.empty() ? std::string("No search has finished yet.") : "<cg>Last search</c>\n" + last),
            "OK", nullptr, 380.f)->show();
    }

    // what the Swift clicks checkbox does, shown by its (i) button
    void showSwiftInfo() {
        FLAlertLayer::create(
            nullptr, "Swift clicks",
            "Lets the bot press and release <cy>several times inside one tick</c>.\n\n"
            "Some levels can't be beaten without it. The bot only does it where it finds "
            "<cy>no other way through</c>.\n\n"
            "Off: at most one press or release per tick. Some levels then have no path.",
            "OK", nullptr, 360.f)->show();
    }

    // what the three click limit rows do, shown by their (i) buttons
    void showClickLimitsInfo() {
        FLAlertLayer::create(
            nullptr, "Click limits",
            "<cy>Hard limits</c> for each player. The bot never clicks faster, even when it is stuck: "
            "<co>a part that needs more has no path</c>.\n\n"
            "- <cy>per second</c>: clicks in any second\n"
            "- <cy>5+ in a row</c>: the rate of any 5 or more clicks, per second\n"
            "- <cy>per tick</c>: only used when <cy>Swift clicks</c> is on\n\n"
            "The defaults (16, 48, 3) are the rules of the Impossible Levels List.",
            "OK", nullptr, 360.f)->show();
    }

    // what the long search does, shown by its (i) button
    void showLongSearchInfo() {
        FLAlertLayer::create(
            nullptr, "Long search",
            "For levels the normal search can't finish.\n\n"
            "The bot keeps looking for a way through, <cy>for hours if needed</c>, while you keep playing. "
            "When it is stuck it goes further back and tries other ways.\n\n"
            "Progress is <cg>saved</c>: stop it or close the game, then start it again on the same level to go on. "
            "The finished route becomes the current macro.\n\n"
            "It uses most of the processor, and <co>some levels may never be solved</c>.",
            "OK", nullptr, 380.f)->show();
    }

    // dark rounded box behind a section of the menu (darker for the boxes inside a section)
    CCScale9Sprite* panel(float width, float height, GLubyte opacity) {
        auto* box = CCScale9Sprite::create("square02_small.png");
        box->setContentSize({width, height});
        box->setColor({0, 0, 0});
        box->setOpacity(opacity);
        return box;
    }

    std::vector<std::filesystem::path> macroFiles() {
        std::vector<std::filesystem::path> files;
        std::error_code error;
        auto const dir = macrosDir();
        if (!std::filesystem::is_directory(dir, error)) return files;
        std::filesystem::directory_iterator it(dir, error), end;
        for (; !error && it != end; it.increment(error)) {
            std::error_code fileError;
            if (!it->is_regular_file(fileError)) continue;
            auto const name = pathText(it->path().filename());
            if (name.ends_with(".gdr.json") || name.ends_with(".gdr") || name.ends_with(".json")) files.push_back(it->path());
        }
        std::sort(files.begin(), files.end(), [](auto const& a, auto const& b) {
            std::error_code errorA;
            std::error_code errorB;
            return std::filesystem::last_write_time(a, errorA) > std::filesystem::last_write_time(b, errorB);
        });
        return files;
    }

    // file name without extension, spaces instead of _, cut to 34 characters
    std::string macroDisplayName(std::filesystem::path const& path) {
        std::string name = pathText(path.filename());
        for (char const* suffix : {".gdr.json", ".gdr", ".json"}) {
            std::string_view const extension = suffix;
            if (name.size() > extension.size() && name.ends_with(extension)) {
                name.resize(name.size() - extension.size());
                break;
            }
        }
        std::replace(name.begin(), name.end(), '_', ' ');
        if (name.size() > 34) name = name.substr(0, 33) + "...";
        return name;
    }

    // ticks and presses of the current macro
    std::string currentMacroText() {
        auto const& macro = SimPlanner::get().macro();
        if (macro.empty()) return "None yet: run the bot, record your inputs or load one.";
        int const ticks = macro.toggles.empty() ? 0 : macro.toggles.back().step + 1;
        double const tps = macro.tps > 0.0 ? macro.tps : 240.0;
        return fmt::format("{} ticks ({:.1f} s), {} inputs", ticks, ticks / tps, macro.inputCount());
    }

}
