// Menu for phones: see touch.hpp.

#include "touch.hpp"

#include "../platform/platform.hpp"

#if !defined(GEODE_IS_ANDROID) && !defined(GEODE_IS_IOS)

namespace ap::ui {
    void showTouchMenu() {}
    void addFloatingButton(PlayLayer*) {}
}

#else

#include "common.hpp"
#include "menu.hpp"

#include "../actions.hpp"
#include "../engine.hpp"
#include "../input_recorder.hpp"
#include "../log.hpp"
#include "../long_search.hpp"
#include "../overlay.hpp"
#include "../paths.hpp"
#include "../recorder.hpp"
#include "../settings.hpp"
#include "../simplanner.hpp"
#include "../tps_bypass.hpp"

#include <Geode/loader/Dirs.hpp>
#include <Geode/modify/AppDelegate.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/ui/TextInput.hpp>

#include <algorithm>
#include <cmath>
#include <functional>

using namespace geode::prelude;

namespace ap::ui {

    namespace {
        // shows a window; the buttons inside its scrolling list must get their touches before the window does
        template <class Popup>
        void open() {
            auto* popup = Popup::create();
            if (!popup) return;
            popup->show();
            handleTouchPriority(popup, true);
        }

        constexpr float kButtonHeight = 42.f;
        constexpr float kRowHeight = 44.f;

        // button that runs a function, at least 40 units high
        CCMenuItemSpriteExtra* bigButton(char const* text, float width, char const* background, std::function<void()> action) {
            auto* back = CCScale9Sprite::create(background);
            back->setContentSize({width, kButtonHeight});
            auto* name = CCLabelBMFont::create(text, "goldFont.fnt");
            name->setScale(std::min(.62f, (width - 12.f) / std::max(1.f, name->getContentSize().width)));
            name->setPosition({width / 2.f, kButtonHeight / 2.f + 2.f});
            back->addChild(name);
            auto* button = CCMenuItemExt::createSpriteExtra(back, [action = std::move(action)](CCMenuItemSpriteExtra*) { action(); });
            button->m_scaleMultiplier = 1.05f;
            return button;
        }

        // starts something in the level once the menu is closed and the level runs again
        void runInLevel(std::function<void()> action) {
            closeAndResume();
            geode::queueInMainThread([action = std::move(action)] { geode::queueInMainThread([action] { action(); }); });
        }

        void stopEverything() {
            auto& planner = SimPlanner::get();
            bool stopped = false;
            if (planner.running()) {
                planner.stop();
                stopped = true;
            }
            if (Engine::get().playing()) {
                Engine::get().stopPlayback();
                stopped = true;
            }
            if (LongSearch::get().running()) {
                LongSearch::get().stop();
                stopped = true;
            }
            if (Recorder::get().enabled()) {
                Recorder::get().toggle(PlayLayer::get());
                stopped = true;
            }
            Notification::create(stopped ? "Laplace: stopped" : "Laplace: nothing is running", NotificationIcon::Info)->show();
        }

        // packs the log and the recorded files into one zip in a folder that a file manager can open
        void packReport() {
            auto const dir = std::filesystem::path(Mod::get()->getConfigDir().native());
            auto const target = dir / "laplace-report.zip";
            auto const pack = [&]() -> Result<size_t> {
                std::error_code error;
                std::filesystem::create_directories(dir, error);
                GEODE_UNWRAP_INTO(auto zip, file::Zip::create(geodePath(target)));
                size_t count = 0;
                auto const add = [&](std::filesystem::path const& path, std::string const& name) -> Result<> {
                    GEODE_UNWRAP_INTO(auto const data, file::readBinary(geodePath(path)).mapErr([](auto const& e) { return e.toString(); }));
                    GEODE_UNWRAP(zip.add(geodePath(name), data));
                    ++count;
                    return Ok();
                };
                (void)add(saveDir() / "laplace.log", "laplace.log");
                for (char const* folder : {"path-check", "recordings", "levels", "macros"}) {
                    std::vector<std::filesystem::path> files;
                    for (std::filesystem::directory_iterator it(saveDir() / folder, error), end; !error && it != end; it.increment(error))
                        if (it->is_regular_file()) files.push_back(it->path());
                    std::sort(files.begin(), files.end(), [](auto const& a, auto const& b) {
                        std::error_code ignored;
                        return std::filesystem::last_write_time(a, ignored) > std::filesystem::last_write_time(b, ignored);
                    });
                    if (files.size() > 12) files.resize(12);
                    for (auto const& path : files) (void)add(path, std::string(folder) + "/" + pathText(path.filename()));
                }
                return Ok(count);
            };
            auto const result = pack();
            if (result.isErr()) {
                FLAlertLayer::create("Report", "Could not write the report: " + result.unwrapErr(), "OK")->show();
                return;
            }
            utils::clipboard::write(pathText(target));
            Log::printf("report: {} files -> {}", result.unwrap(), pathText(target));
            FLAlertLayer::create(nullptr, "Report",
                                 fmt::format("<cg>{} files</c> packed into\n{}\n\nOpen it with a file manager and send it. The path is in the clipboard.",
                                             result.unwrap(), pathText(target)),
                                 "OK", nullptr, 380.f)->show();
        }

        // window whose content scrolls: rows of kRowHeight, added from top to bottom
        class ListWindow : public Window {
        protected:
            ScrollLayer* m_list = nullptr;
            CCMenu* m_rows = nullptr;
            float m_width = 0.f;
            int m_count = 0;

            bool initList(char const* title, int rows, float footer = 0.f) {
                auto const win = CCDirector::sharedDirector()->getWinSize();
                float const width = std::min(430.f, win.width - 70.f);
                float const height = win.height - 24.f;
                if (!initWindow(width, height, title)) return false;
                m_width = width - 30.f;
                float const visible = height - 48.f - footer;
                float const content = std::max(visible, kRowHeight * static_cast<float>(rows));
                auto* back = panel(m_width + 6.f, visible + 6.f);
                m_mainLayer->addChildAtPosition(back, Anchor::Bottom, ccp(0.f, 12.f + footer + visible / 2.f));
                m_list = ScrollLayer::create({m_width, visible});
                m_list->setPosition({(width - m_width) / 2.f, 12.f + footer});
                m_list->m_contentLayer->setContentHeight(content);
                m_rows = CCMenu::create();
                m_rows->ignoreAnchorPointForPosition(false);
                m_rows->setAnchorPoint({0.f, 0.f});
                m_rows->setPosition({0.f, 0.f});
                m_rows->setContentSize({m_width, content});
                m_list->m_contentLayer->addChild(m_rows);
                m_mainLayer->addChild(m_list);
                m_list->scrollToTop();
                return true;
            }

            // middle height of the next row
            float nextRow() {
                float const top = m_rows->getContentSize().height;
                float const y = top - kRowHeight * (static_cast<float>(m_count) + .5f);
                if (m_count % 2 == 0) {
                    auto* stripe = panel(m_width, kRowHeight - 2.f, 45);
                    stripe->setPosition({m_width / 2.f, y});
                    m_rows->addChild(stripe, -1);
                }
                ++m_count;
                return y;
            }

            CCLabelBMFont* rowName(std::string const& text, float y, float room) {
                auto* name = label(text, .42f);
                name->setAnchorPoint({0.f, .5f});
                name->setScale(std::min(.42f, room / std::max(1.f, name->getContentSize().width)));
                name->setPosition({10.f, y});
                m_rows->addChild(name);
                return name;
            }

            // (i) right of the name, with a touch area larger than the icon
            void rowInfo(CCLabelBMFont* name, void (*show)()) {
                auto* area = CCNode::create();
                area->setContentSize({36.f, 40.f});
                auto* icon = CCSprite::createWithSpriteFrameName("GJ_infoIcon_001.png");
                icon->setScale(.7f);
                icon->setPosition({18.f, 20.f});
                area->addChild(icon);
                auto* info = CCMenuItemExt::createSpriteExtra(area, [show](CCMenuItemSpriteExtra*) { show(); });
                info->setPosition({name->getPositionX() + name->getScaledContentSize().width + 20.f, name->getPositionY()});
                m_rows->addChild(info);
            }

            CCMenuItemToggler* rowToggle(float y, bool on, std::function<void(bool)> changed) {
                auto* toggler = CCMenuItemExt::createTogglerWithStandardSprites(.95f, [changed = std::move(changed)](CCMenuItemToggler* self) { changed(!self->isToggled()); });
                toggler->toggle(on);
                toggler->setPosition({m_width - 26.f, y});
                m_rows->addChild(toggler);
                return toggler;
            }

            CCMenuItemSpriteExtra* rowButton(char const* text, float width, float x, float y, char const* background, std::function<void()> action) {
                auto* button = bigButton(text, width, background, std::move(action));
                button->setScale(.95f);
                button->m_baseScale = .95f;
                button->setPosition({x, y});
                m_rows->addChild(button);
                return button;
            }
        };

        class TouchSettings : public ListWindow {
            struct Toggle {
                char const* key;
                char const* name;
                void (*info)();
            };
            struct Number {
                char const* key;
                char const* name;
                double min, max, step;
                bool isFloat = false;
                void (*info)() = nullptr;
                CCLabelBMFont* value = nullptr;
            };
            static constexpr Toggle kToggles[] = {
                {"overlay", "Show the path", nullptr},
                {"show-status", "Show the bot info", nullptr},
                {"safe-mode", "Safe mode", nullptr},
                {"anti-secret-way", "Anti-secret-way", showAntiSecretInfo},
                {"human-clicks", "Human clicks", nullptr},
                {"center-clicks", "Center clicks", nullptr},
                {"swift-clicks", "Swift clicks", showSwiftInfo},
                {"fast-search", "Fastest search (warmer phone)", nullptr},
                {"auto-reset", "Auto reset (live)", nullptr},
                {"save-on-death", "Save my run on death", nullptr},
                {"tps-bypass", "TPS Bypass", nullptr},
            };
            std::vector<Number> m_numbers;
            std::vector<CCMenuItemToggler*> m_toggles;
            CCLabelBMFont* m_corner = nullptr;
            CCLabelBMFont* m_tpsNote = nullptr;

            static double read(Number const& number) {
                return number.isFloat ? Mod::get()->getSettingValue<double>(number.key)
                                      : static_cast<double>(Mod::get()->getSettingValue<int64_t>(number.key));
            }

            void showValues() {
                for (auto const& number : m_numbers) number.value->setString(fmt::format("{:g}", read(number)).c_str());
                for (size_t i = 0; i < m_toggles.size(); ++i) m_toggles[i]->toggle(Mod::get()->getSettingValue<bool>(kToggles[i].key));
                m_corner->setString(kStatusCorners[Settings::get().statusCorner]);
                showTpsNote();
            }

            void showTpsNote() {
                std::string note;
                if (std::string const& problem = platform::stepCountProblem(); !problem.empty()) note = "Not available: " + problem;
                else if (tps_bypass::conflictDetected()) note = "Off: " + tps_bypass::conflictReason();
                m_tpsNote->setString(note.c_str());
                m_tpsNote->setScale(std::min(.5f, (m_width - 20.f) / std::max(1.f, m_tpsNote->getContentSize().width)));
            }

            void step(size_t index, double by) {
                auto const& number = m_numbers[index];
                double const value = std::clamp(read(number) + by, number.min, number.max);
                if (number.isFloat) Mod::get()->setSettingValue<double>(number.key, value);
                else Mod::get()->setSettingValue<int64_t>(number.key, std::llround(value));
                showValues();
            }

            bool initSettings() {
                m_numbers = {
                    {"max-cps", "Max clicks per second", 2, 60, 1},
                    {"max-presses-per-tick", "Max presses per tick", 1, 5, 1, false, showMaxPressesInfo},
                    {"search-beam", "States kept per tick", 100, 2400, 50},
                    {"search-time-limit", "Offline time limit (s, 0: none)", 0, 3600, 30},
                    {"tps-value", "TPS", 10, 10000, 60, true},
                };
                if (!initList("Settings", static_cast<int>(std::size(kToggles) + m_numbers.size()) + 5)) return false;
                for (auto const& toggle : kToggles) {
                    float const y = nextRow();
                    auto* name = rowName(toggle.name, y, m_width - 110.f);
                    if (toggle.info) rowInfo(name, toggle.info);
                    m_toggles.push_back(rowToggle(y, Mod::get()->getSettingValue<bool>(toggle.key), [this, key = toggle.key](bool on) {
                        Mod::get()->setSettingValue<bool>(key, on);
                        Settings::get().reload();
                        Overlay::applySettings();
                        showTpsNote();
                    }));
                }
                float const noteY = nextRow();
                m_tpsNote = CCLabelBMFont::create("", "chatFont.fnt");
                m_tpsNote->setColor({255, 180, 110});
                m_tpsNote->setPosition({m_width / 2.f, noteY});
                m_rows->addChild(m_tpsNote);
                for (size_t i = 0; i < m_numbers.size(); ++i) {
                    auto& number = m_numbers[i];
                    float const y = nextRow();
                    auto* name = rowName(number.name, y, m_width - 205.f);
                    if (number.info) rowInfo(name, number.info);
                    rowButton("-", 44.f, m_width - 142.f, y, "GJ_button_04.png", [this, i] { step(i, -m_numbers[i].step); });
                    number.value = label("", .45f);
                    number.value->setPosition({m_width - 84.f, y});
                    m_rows->addChild(number.value);
                    rowButton("+", 44.f, m_width - 26.f, y, "GJ_button_04.png", [this, i] { step(i, m_numbers[i].step); });
                }
                float const cornerY = nextRow();
                rowName("Bot info position", cornerY, m_width - 190.f);
                m_corner = label("", .42f);
                m_corner->setPosition({m_width - 135.f, cornerY});
                m_rows->addChild(m_corner);
                rowButton("Move", 70.f, m_width - 40.f, cornerY, "GJ_button_04.png", [this] {
                    Mod::get()->setSettingValue<std::string>("status-position", kStatusCorners[(Settings::get().statusCorner + 1) % 4]);
                    Settings::get().reload();
                    Overlay::applySettings();
                    showValues();
                });
                float const buttonY = nextRow();
                rowName("Floating button", buttonY, m_width - 130.f);
                rowButton("Reset place", 110.f, m_width - 60.f, buttonY, "GJ_button_04.png", [] {
                    Mod::get()->setSavedValue<bool>("button-placed", false);
                    Notification::create("Laplace: the button is back in its place in the next level", NotificationIcon::Success)->show();
                });
                float const resetY = nextRow();
                rowButton("Reset to defaults", 180.f, m_width / 2.f, resetY, "GJ_button_06.png", [this] {
                    resetSettingsToDefaults();
                    showValues();
                });
                nextRow();
                showValues();
                return true;
            }

        public:
            static TouchSettings* create() {
                auto* popup = new TouchSettings();
                if (popup->initSettings()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }
        };

        class TouchMacros : public ListWindow {
            bool initMacros() {
                auto files = macroFiles();
                if (files.size() > 60) files.resize(60);
                if (!initList("Load a macro", std::max(1, static_cast<int>(files.size())))) return false;
                if (files.empty()) {
                    auto* none = textArea("No macros yet. Each level solved by the bot is saved here, and Export adds the current one.", .7f, m_width - 30.f);
                    none->setPosition({m_width / 2.f, m_rows->getContentSize().height / 2.f});
                    m_rows->addChild(none);
                    return true;
                }
                for (auto const& path : files) {
                    float const y = nextRow();
                    auto* name = CCLabelBMFont::create(macroDisplayName(path).c_str(), "chatFont.fnt");
                    name->setAnchorPoint({0.f, .5f});
                    name->setScale(std::min(.8f, (m_width - 110.f) / std::max(1.f, name->getContentSize().width)));
                    name->setPosition({10.f, y});
                    m_rows->addChild(name);
                    rowButton("Play", 76.f, m_width - 44.f, y, "GJ_button_01.png", [path] {
                        if (!PlayLayer::get()) {
                            Notification::create("Laplace: open the level first", NotificationIcon::Warning)->show();
                            return;
                        }
                        auto result = importGDR(path);
                        if (result.isErr()) {
                            Notification::create("Laplace: can't play this macro: " + result.unwrapErr(), NotificationIcon::Error)->show();
                            return;
                        }
                        runInLevel([file = std::move(result).unwrap()] { actions::playFile(file); });
                    });
                }
                return true;
            }

        public:
            static TouchMacros* create() {
                auto* popup = new TouchMacros();
                if (popup->initMacros()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }
        };

        class TouchLongSearch : public Window {
            SimpleTextArea* m_status = nullptr;
            CCMenuItemSpriteExtra* m_start = nullptr;
            CCMenuItemSpriteExtra* m_stop = nullptr;

            bool initLongSearch() {
                if (!initWindow(380.f, 220.f, "Long search")) return false;
                m_status = textArea("", .75f, 340.f);
                m_mainLayer->addChildAtPosition(m_status, Anchor::Center, ccp(0.f, 14.f));
                m_start = bigButton(LongSearch::hasSaved() ? "Resume" : "Start", 130.f, "GJ_button_01.png", [this] {
                    std::string why;
                    bool const started = LongSearch::get().start(PlayLayer::get(), why);
                    refresh(0.f);
                    if (!started && !why.empty()) m_status->setText(why);
                });
                m_stop = bigButton("Stop", 130.f, "GJ_button_06.png", [this] {
                    LongSearch::get().stop();
                    refresh(0.f);
                });
                m_buttonMenu->addChildAtPosition(m_start, Anchor::Bottom, ccp(-70.f, 34.f));
                m_buttonMenu->addChildAtPosition(m_stop, Anchor::Bottom, ccp(-70.f, 34.f));
                m_buttonMenu->addChildAtPosition(bigButton("What is it?", 130.f, "GJ_button_04.png", showLongSearchInfo), Anchor::Bottom, ccp(70.f, 34.f));
                refresh(0.f);
                this->schedule(schedule_selector(TouchLongSearch::refresh), .5f);
                return true;
            }

            void refresh(float) {
                bool const running = LongSearch::get().running();
                m_status->setText(LongSearch::get().statusText());
                m_start->setVisible(!running);
                m_stop->setVisible(running);
            }

        public:
            static TouchLongSearch* create() {
                auto* popup = new TouchLongSearch();
                if (popup->initLongSearch()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }
        };

        // recording and bug reports
        class TouchMore : public ListWindow {
            bool initMore() {
                if (!initList("More", 4)) return false;
                float y = nextRow();
                rowName("Record my inputs as a macro", y, m_width - 70.f);
                rowToggle(y, InputRecorder::get().enabled(), [](bool on) { InputRecorder::get().setEnabled(on); });
                y = nextRow();
                rowName("Record the game (bug reports)", y, m_width - 70.f);
                rowToggle(y, Recorder::get().enabled(), [](bool) { actions::record(); });
                y = nextRow();
                rowName("Pack log and files to send", y, m_width - 120.f);
                rowButton("Pack", 90.f, m_width - 52.f, y, "GJ_button_01.png", packReport);
                y = nextRow();
                rowButton("Discord", 110.f, m_width / 2.f - 62.f, y, "GJ_button_04.png", [] { web::openLinkInBrowser("https://discord.gg/S4QzXYf65G"); });
                rowButton("Ko-fi (APT)", 110.f, m_width / 2.f + 62.f, y, "GJ_button_04.png", [] { web::openLinkInBrowser("https://ko-fi.com/aliaky"); });
                return true;
            }

        public:
            static TouchMore* create() {
                auto* popup = new TouchMore();
                if (popup->initMore()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }
        };

        class TouchMenu : public Window {
            SimpleTextArea* m_status = nullptr;

            static std::string statusText() {
                if (!PlayLayer::get()) return "Open a level to use the bot.";
                auto const text = SimPlanner::get().statusText();
                if (Engine::get().playing()) return "Playing the macro.";
                if (SimPlanner::get().running() && !text.empty()) return text;
                if (LongSearch::get().running()) return LongSearch::get().shortStatus();
                return currentMacroText();
            }

            void refresh(float) { m_status->setText(statusText()); }

            bool initMenu() {
                if (!initWindow(410.f, 262.f, "Laplace")) return false;
                m_status = textArea(statusText(), .7f, 370.f);
                m_mainLayer->addChildAtPosition(m_status, Anchor::Top, ccp(0.f, -52.f));

                auto const inLevel = [](std::function<void()> action) {
                    return [action = std::move(action)] {
                        if (PlayLayer::get()) return runInLevel(action);
                        Notification::create("Laplace: open a level first", NotificationIcon::Warning)->show();
                    };
                };
                struct Entry {
                    char const* name;
                    char const* background;
                    std::function<void()> action;
                };
                char const* const green = "GJ_button_01.png";
                char const* const gray = "GJ_button_04.png";
                Entry const entries[] = {
                    {"Start live", green, inLevel([] { if (!SimPlanner::get().running()) actions::solve(true); })},
                    {"Start offline", green, inLevel([] { if (!SimPlanner::get().running()) actions::solve(false); })},
                    {"Stop", "GJ_button_06.png", [this] { stopEverything(); refresh(0.f); }},
                    {"Play", green, inLevel([] { if (!actions::playing()) actions::play(); })},
                    {"Export", gray, [] { actions::exportMacro(); }},
                    {"Load", gray, [] { open<TouchMacros>(); }},
                    {"Long search", gray, [] { open<TouchLongSearch>(); }},
                    {"Settings", gray, [] { open<TouchSettings>(); }},
                    {"More", gray, [] { open<TouchMore>(); }},
                };
                for (size_t i = 0; i < std::size(entries); ++i) {
                    float const x = (static_cast<float>(i % 3) - 1.f) * 128.f;
                    float const y = 20.f - 52.f * static_cast<float>(i / 3);
                    m_buttonMenu->addChildAtPosition(bigButton(entries[i].name, 120.f, entries[i].background, entries[i].action), Anchor::Center, ccp(x, y));
                }
                this->schedule(schedule_selector(TouchMenu::refresh), .5f);
                return true;
            }

        public:
            static TouchMenu* create() {
                auto* popup = new TouchMenu();
                if (popup->initMenu()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }
        };

        // Small round button in the level. It takes its touches before the game sees them, so they never make the
        // player jump. Dragging moves it, and it stays there.
        class FloatingButton : public CCNode, public CCTouchDelegate {
            static constexpr float kSize = 40.f;
            static constexpr float kDragStart = 10.f;
            CCPoint m_touchStart;
            CCPoint m_placeStart;
            bool m_dragging = false;

            bool init() override {
                if (!CCNode::init()) return false;
                setContentSize({kSize, kSize});
                setAnchorPoint({.5f, .5f});
                setID("menu-button"_spr);
                auto* letter = CCLabelBMFont::create("L", "goldFont.fnt");
                auto* circle = CircleButtonSprite::create(letter, CircleBaseColor::Green, CircleBaseSize::Medium);
                circle->setScale((kSize - 4.f) / std::max(1.f, circle->getContentSize().width));
                circle->setPosition({kSize / 2.f, kSize / 2.f});
                circle->setOpacity(120);
                letter->setOpacity(160);
                addChild(circle);
                return true;
            }

            // keeps the whole button on the part of the screen without camera holes and round corners
            static CCPoint inside(CCPoint place) {
                auto const safe = geode::utils::getSafeAreaRect();
                float const half = kSize / 2.f + 2.f;
                return {std::clamp(place.x, safe.getMinX() + half, std::max(safe.getMinX() + half, safe.getMaxX() - half)),
                        std::clamp(place.y, safe.getMinY() + half, std::max(safe.getMinY() + half, safe.getMaxY() - half))};
            }

            void onEnter() override {
                CCNode::onEnter();
                CCDirector::sharedDirector()->getTouchDispatcher()->addTargetedDelegate(this, -100000, true);
            }

            void onExit() override {
                CCDirector::sharedDirector()->getTouchDispatcher()->removeDelegate(this);
                CCNode::onExit();
            }

            bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
                auto* pl = PlayLayer::get();
                // windows and the pause menu lie above the button
                if (!isVisible() || !pl || pl->m_isPaused || menuOpen()) return false;
                auto const at = touch->getLocation();
                if (!CCRect(getPositionX() - kSize / 2.f, getPositionY() - kSize / 2.f, kSize, kSize).containsPoint(at)) return false;
                m_touchStart = at;
                m_placeStart = getPosition();
                m_dragging = false;
                return true;
            }

            void ccTouchMoved(CCTouch* touch, CCEvent*) override {
                auto const moved = touch->getLocation() - m_touchStart;
                if (!m_dragging && std::hypot(moved.x, moved.y) < kDragStart) return;
                m_dragging = true;
                setPosition(inside(m_placeStart + moved));
            }

            void ccTouchEnded(CCTouch*, CCEvent*) override {
                if (!m_dragging) {
                    toggleMenu();
                    return;
                }
                auto const win = CCDirector::sharedDirector()->getWinSize();
                Mod::get()->setSavedValue<double>("button-x", getPositionX() / win.width);
                Mod::get()->setSavedValue<double>("button-y", getPositionY() / win.height);
                Mod::get()->setSavedValue<bool>("button-placed", true);
            }

            void ccTouchCancelled(CCTouch*, CCEvent*) override { m_dragging = false; }

        public:
            static FloatingButton* create() {
                auto* button = new FloatingButton();
                if (button->init()) {
                    button->autorelease();
                    button->place();
                    return button;
                }
                delete button;
                return nullptr;
            }

            // where the player put it, otherwise the upper left, away from where thumbs rest
            void place() {
                auto const win = CCDirector::sharedDirector()->getWinSize();
                CCPoint at{0.f, win.height - 60.f};
                if (Mod::get()->getSavedValue<bool>("button-placed", false))
                    at = CCPoint{static_cast<float>(Mod::get()->getSavedValue<double>("button-x", 0.0)) * win.width,
                          static_cast<float>(Mod::get()->getSavedValue<double>("button-y", 0.8)) * win.height};
                setPosition(inside(at));
            }
        };
    }

    void showTouchMenu() {
        open<TouchMenu>();
    }

    void addFloatingButton(PlayLayer* pl) {
        if (pl->getChildByID("menu-button"_spr)) return;
        if (auto* button = FloatingButton::create()) pl->addChild(button, 1001);
    }

}

// Another app is in front: the system may end the game at any time there and slows its threads down, so the long search
// stops, which saves it, and goes on when the game is back.
class $modify(APTouchAppDelegate, AppDelegate) {
    static inline bool s_resumeSearch = false;

    void applicationDidEnterBackground() {
        if (ap::LongSearch::get().running()) {
            s_resumeSearch = true;
            ap::LongSearch::get().stop();
            ap::Log::print("long search: saved, the game is in the background");
        }
        AppDelegate::applicationDidEnterBackground();
    }

    void applicationWillEnterForeground() {
        AppDelegate::applicationWillEnterForeground();
        if (!s_resumeSearch) return;
        s_resumeSearch = false;
        std::string why;
        if (auto* pl = PlayLayer::get(); pl && !ap::LongSearch::get().start(pl, why) && !why.empty()) ap::Log::printf("long search: {}", why);
    }
};

class $modify(APTouchPauseLayer, PauseLayer) {
    // entry in the pause menu: with the other round buttons on the left, or at the left edge
    void customSetup() {
        PauseLayer::customSetup();
        auto* sprite = CircleButtonSprite::create(CCLabelBMFont::create("L", "goldFont.fnt"), CircleBaseColor::Green, CircleBaseSize::Medium);
        auto* button = CCMenuItemExt::createSpriteExtra(sprite, [](CCMenuItemSpriteExtra*) { ap::ui::toggleMenu(); });
        button->setID("open-menu"_spr);
        if (auto* menu = this->getChildByID("left-button-menu")) {
            menu->addChild(button);
            menu->updateLayout();
            return;
        }
        auto const safe = geode::utils::getSafeAreaRect();
        auto* menu = CCMenu::create();
        menu->setID("menu"_spr);
        menu->setPosition({safe.getMinX() + 32.f, safe.getMidY()});
        menu->addChild(button);
        this->addChild(menu, 10);
    }
};

#endif
