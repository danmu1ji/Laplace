// Menu for phones: see touch.hpp.

#include "touch.hpp"

#include "../platform/platform.hpp"

#if !defined(GEODE_IS_ANDROID) && !defined(GEODE_IS_IOS)

namespace ap::ui {
    void showTouchMenu() {}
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
#include <Geode/ui/Scrollbar.hpp>
#include <Geode/ui/TextInput.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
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

        // CCMenu clipped to its ScrollLayer so off-screen rows never steal touches outside the list
        class ClippedMenu : public CCMenu {
            ScrollLayer* m_clip = nullptr;

        public:
            static ClippedMenu* create(ScrollLayer* clip) {
                auto* menu = new ClippedMenu();
                if (menu->init()) {
                    menu->m_clip = clip;
                    menu->autorelease();
                    return menu;
                }
                delete menu;
                return nullptr;
            }

            bool ccTouchBegan(CCTouch* touch, CCEvent* event) override {
                if (m_clip) {
                    auto const local = m_clip->convertToNodeSpace(touch->getLocation());
                    if (!CCRect{CCPointZero, m_clip->getContentSize()}.containsPoint(local)) return false;
                }
                return CCMenu::ccTouchBegan(touch, event);
            }
        };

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
                float const visible = height - 48.f - footer;
                float const content = std::max(visible, kRowHeight * static_cast<float>(rows));
                bool const scrollable = content > visible + 1.f;
                float const barSpace = scrollable ? 14.f : 0.f;
                m_width = width - 30.f - barSpace;
                float const listX = -barSpace / 2.f;
                float const listY = 12.f + footer + visible / 2.f;
                auto* back = panel(m_width + 6.f, visible + 6.f);
                m_mainLayer->addChildAtPosition(back, Anchor::Bottom, ccp(listX, listY));
                m_list = ScrollLayer::create({m_width, visible});
                m_list->setStealingTouches(true);
                m_list->m_contentLayer->setContentHeight(content);
                m_rows = ClippedMenu::create(m_list);
                m_rows->ignoreAnchorPointForPosition(false);
                m_rows->setAnchorPoint({0.f, 0.f});
                m_rows->setPosition({0.f, 0.f});
                m_rows->setContentSize({m_width, content});
                m_list->m_contentLayer->addChild(m_rows);
                m_mainLayer->addChildAtPosition(m_list, Anchor::Bottom, ccp(listX, listY));
                if (scrollable) {
                    auto* bar = Scrollbar::create(m_list);
                    m_mainLayer->addChildAtPosition(bar, Anchor::Bottom, ccp(listX + m_width / 2.f + 10.f, listY));
                }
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

        class NumberEditPopup : public Window {
            TextInput* m_input = nullptr;
            std::function<void(double)> m_onApply;

            void apply() {
                std::string const text = m_input ? m_input->getString() : std::string{};
                char* end = nullptr;
                double const parsed = std::strtod(text.c_str(), &end);
                if (end == text.c_str() || !std::isfinite(parsed)) {
                    Notification::create("Laplace: enter a valid number", NotificationIcon::Warning)->show();
                    return;
                }
                if (m_onApply) m_onApply(parsed);
                onClose(nullptr);
            }

            bool initEdit(char const* title, double current, double min, double max, bool isFloat, std::function<void(double)> onApply) {
                if (!initWindow(310.f, 176.f, title)) return false;
                m_onApply = std::move(onApply);
                auto* hint = textArea(fmt::format("{:g} to {:g}{}", min, max, isFloat ? " (decimals ok)" : ""), .62f, 270.f, kGray);
                m_mainLayer->addChildAtPosition(hint, Anchor::Top, ccp(0.f, -44.f));
                std::string const start = fmt::format("{:g}", current);
                m_input = TextInput::create(220.f, start, "bigFont.fnt");
                m_input->setCommonFilter(isFloat ? CommonFilter::UFloat : CommonFilter::Uint);
                m_input->setNumericMode(true);
                m_input->setMaxCharCount(10);
                m_input->setString(start);
                m_input->setEnterCallback([this](std::string const&) { apply(); });
                m_mainLayer->addChildAtPosition(m_input, Anchor::Center, ccp(0.f, -2.f));
                m_buttonMenu->addChildAtPosition(bigButton("Cancel", 104.f, "GJ_button_04.png", [this] { onClose(nullptr); }), Anchor::Bottom, ccp(-58.f, 30.f));
                m_buttonMenu->addChildAtPosition(bigButton("OK", 104.f, "GJ_button_01.png", [this] { apply(); }), Anchor::Bottom, ccp(58.f, 30.f));
                return true;
            }

        public:
            static void openFor(char const* title, double current, double min, double max, bool isFloat, std::function<void(double)> onApply) {
                auto* popup = new NumberEditPopup();
                if (!popup->initEdit(title, current, min, max, isFloat, std::move(onApply))) {
                    delete popup;
                    return;
                }
                popup->autorelease();
                popup->show();
                handleTouchPriority(popup, true);
                geode::queueInMainThread([input = Ref(popup->m_input)] {
                    if (input && input->getParent()) input->focus();
                });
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
                {"find-secret-ways", "Find secret ways", showFindSecretInfo},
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
                for (auto const& number : m_numbers) {
                    number.value->setString(fmt::format("{:g}", read(number)).c_str());
                    number.value->setScale(std::min(.45f, 56.f / std::max(1.f, number.value->getContentSize().width)));
                }
                for (size_t i = 0; i < m_toggles.size(); ++i) m_toggles[i]->toggle(Mod::get()->getSettingValue<bool>(kToggles[i].key));
                m_corner->setString(kStatusCorners[Settings::get().statusCorner]);
                m_corner->setScale(std::min(.4f, 90.f / std::max(1.f, m_corner->getContentSize().width)));
                showTpsNote();
            }

            void showTpsNote() {
                if (!m_tpsNote) return;
                std::string note;
                if (std::string const& problem = platform::stepCountProblem(); !problem.empty()) note = "Not available: " + problem;
                else if (tps_bypass::conflictDetected()) note = "Off: " + tps_bypass::conflictReason();
                m_tpsNote->setString(note.c_str());
                m_tpsNote->setScale(std::min(.5f, (m_width - 20.f) / std::max(1.f, m_tpsNote->getContentSize().width)));
            }

            void setNumber(size_t index, double raw) {
                auto const& number = m_numbers[index];
                double const value = std::clamp(raw, number.min, number.max);
                if (number.isFloat) Mod::get()->setSettingValue<double>(number.key, value);
                else Mod::get()->setSettingValue<int64_t>(number.key, std::llround(value));
                Settings::get().reload();
                showValues();
            }

            void step(size_t index, double by) { setNumber(index, read(m_numbers[index]) + by); }

            void editNumber(size_t index) {
                auto const& number = m_numbers[index];
                NumberEditPopup::openFor(number.name, read(number), number.min, number.max, number.isFloat,
                                         [self = Ref(this), index](double value) {
                                             if (self->getParent()) self->setNumber(index, value);
                                         });
            }

            bool initSettings() {
                m_numbers = {
                    {"click-limit-second", "Max clicks per second", 2, 60, 1, false, showClickLimitsInfo},
                    {"click-limit-stint", "Max click rate, 5+ in a row", 2, 240, 1, false, showClickLimitsInfo},
                    {"max-presses-per-tick", "Max clicks per tick", 1, 5, 1, false, showClickLimitsInfo},
                    {"search-beam", "States kept per tick", 100, 2400, 50},
                    {"search-time-limit", "Offline time limit (s, 0: none)", 0, 3600, 30},
                    {"tps-value", "TPS", 10, 10000, 60, true},
                };
                bool const hasTpsNote = !platform::stepCountProblem().empty() || tps_bypass::conflictDetected();
                int const totalRows = static_cast<int>(std::size(kToggles) + m_numbers.size()) + (hasTpsNote ? 3 : 2);
                if (!initList("Settings", totalRows)) return false;
                for (auto const& toggle : kToggles) {
                    float const y = nextRow();
                    auto* name = rowName(toggle.name, y, m_width - 110.f);
                    if (toggle.info) rowInfo(name, toggle.info);
                    m_toggles.push_back(rowToggle(y, Mod::get()->getSettingValue<bool>(toggle.key), [this, key = toggle.key](bool on) {
                        Mod::get()->setSettingValue<bool>(key, on);
                        Settings::get().reload();
                        Overlay::applySettings();
                        // one of the two secret way options turns the other one off
                        for (size_t k = 0; k < m_toggles.size(); ++k)
                            if (std::string_view(kToggles[k].key) != key) m_toggles[k]->toggle(Mod::get()->getSettingValue<bool>(kToggles[k].key));
                        showTpsNote();
                    }));
                }
                if (hasTpsNote) {
                    float const noteY = nextRow();
                    m_tpsNote = CCLabelBMFont::create("", "chatFont.fnt");
                    m_tpsNote->setColor({255, 180, 110});
                    m_tpsNote->setPosition({m_width / 2.f, noteY});
                    m_rows->addChild(m_tpsNote);
                }
                for (size_t i = 0; i < m_numbers.size(); ++i) {
                    auto& number = m_numbers[i];
                    float const y = nextRow();
                    auto* name = rowName(number.name, y, m_width - (number.info ? 222.f : 185.f));
                    if (number.info) rowInfo(name, number.info);
                    rowButton("-", 44.f, m_width - 142.f, y, "GJ_button_04.png", [this, i] { step(i, -m_numbers[i].step); });
                    auto* valueBox = panel(66.f, 36.f, 110);
                    number.value = label("", .45f);
                    number.value->setPosition({33.f, 18.f});
                    valueBox->addChild(number.value);
                    auto* valueBtn = CCMenuItemExt::createSpriteExtra(valueBox, [this, i](CCMenuItemSpriteExtra*) { editNumber(i); });
                    valueBtn->m_scaleMultiplier = 1.05f;
                    valueBtn->setPosition({m_width - 84.f, y});
                    m_rows->addChild(valueBtn);
                    rowButton("+", 44.f, m_width - 26.f, y, "GJ_button_04.png", [this, i] { step(i, m_numbers[i].step); });
                }
                float const cornerY = nextRow();
                rowName("Bot info position", cornerY, m_width - 200.f);
                m_corner = label("", .4f);
                m_corner->setPosition({m_width - 132.f, cornerY});
                m_rows->addChild(m_corner);
                rowButton("Move", 70.f, m_width - 40.f, cornerY, "GJ_button_04.png", [this] {
                    Mod::get()->setSettingValue<std::string>("status-position", kStatusCorners[(Settings::get().statusCorner + 1) % 4]);
                    Settings::get().reload();
                    Overlay::applySettings();
                    showValues();
                });
                float const resetY = nextRow();
                rowButton("Reset to defaults", 180.f, m_width / 2.f, resetY, "GJ_button_06.png", [this] {
                    resetSettingsToDefaults();
                    showValues();
                });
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
            CCMenuItemSpriteExtra* m_resume = nullptr;
            CCMenuItemSpriteExtra* m_stop = nullptr;
            bool m_saved = false;

            bool initLongSearch() {
                if (!initWindow(380.f, 220.f, "Long search")) return false;
                m_status = textArea("", .75f, 340.f);
                m_mainLayer->addChildAtPosition(m_status, Anchor::Center, ccp(0.f, 14.f));
                m_saved = LongSearch::hasSaved();
                auto const start = [this] {
                    std::string why;
                    bool const started = LongSearch::get().start(PlayLayer::get(), why);
                    refresh(0.f);
                    if (!started && !why.empty()) m_status->setText(why);
                };
                m_start = bigButton("Start", 130.f, "GJ_button_01.png", start);
                m_resume = bigButton("Resume", 130.f, "GJ_button_01.png", start);
                m_stop = bigButton("Stop", 130.f, "GJ_button_06.png", [this] {
                    LongSearch::get().stop();
                    m_saved = LongSearch::hasSaved();
                    refresh(0.f);
                });
                m_buttonMenu->addChildAtPosition(m_start, Anchor::Bottom, ccp(-70.f, 34.f));
                m_buttonMenu->addChildAtPosition(m_resume, Anchor::Bottom, ccp(-70.f, 34.f));
                m_buttonMenu->addChildAtPosition(m_stop, Anchor::Bottom, ccp(-70.f, 34.f));
                m_buttonMenu->addChildAtPosition(bigButton("What is it?", 130.f, "GJ_button_04.png", showLongSearchInfo), Anchor::Bottom, ccp(70.f, 34.f));
                refresh(0.f);
                this->schedule(schedule_selector(TouchLongSearch::refresh), .5f);
                return true;
            }

            void refresh(float) {
                bool const running = LongSearch::get().running();
                m_status->setText(LongSearch::get().statusText());
                m_start->setVisible(!running && !m_saved);
                m_resume->setVisible(!running && m_saved);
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

    }

    void showTouchMenu() {
        open<TouchMenu>();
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
    // entry in the pause menu: Laplace logo squircle in the left button column, or bottom-left if NodeIDs isn't loaded
    void customSetup() {
        PauseLayer::customSetup();
        CCNode* icon = nullptr;
        if (auto* logo = CCSprite::create("laplace_button.png"_spr)) {
            if (logo->getContentSize().width > 0.f) {
                logo->setScale(28.f / logo->getContentSize().width);
                icon = logo;
            }
        }
        if (!icon) icon = CircleButtonSprite::create(CCLabelBMFont::create("L", "goldFont.fnt"), CircleBaseColor::Green, CircleBaseSize::Small);
        auto* button = CCMenuItemExt::createSpriteExtra(icon, [](CCMenuItemSpriteExtra*) { ap::ui::toggleMenu(); });
        button->setID("open-menu"_spr);
        if (auto* menu = this->getChildByIDRecursive("left-button-menu")) {
            menu->addChild(button);
            menu->updateLayout();
            return;
        }
        auto const safe = geode::utils::getSafeAreaRect();
        auto* menu = CCMenu::create();
        menu->setID("menu"_spr);
        menu->setPosition({safe.getMinX() + 36.f, safe.getMinY() + 36.f});
        menu->addChild(button);
        this->addChild(menu, 10);
    }
};

#endif
