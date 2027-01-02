// The F1 menu and its popups: main window, settings, keys, macros list.

#include "menu.hpp"

#include "common.hpp"
#include "touch.hpp"

#include "../actions.hpp"
#include "../input_recorder.hpp"
#include "../long_search.hpp"
#include "../simplanner.hpp"
#include "../overlay.hpp"
#include "../platform/platform.hpp"
#include "../settings.hpp"
#include "../tps_bypass.hpp"

#include <Geode/Geode.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextArea.hpp>
#include <Geode/ui/TextInput.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <vector>
#include "../paths.hpp"

using namespace geode::prelude;

namespace ap::ui {

    namespace {

        bool s_capturing = false;

        class SettingsPopup : public Window {
            struct NumberRow {
                char const* key;
                double min;
                double max;
                double step;
                bool isFloat = false;
                TextInput* input = nullptr;
            };
            std::vector<NumberRow> m_rows;
            CCLabelBMFont* m_corner = nullptr;
            CCLabelBMFont* m_tpsNote = nullptr;
            static constexpr char const* kToggleKeys[] = {
                "auto-reset", "fast-search", "tps-bypass", "center-clicks", "human-clicks", "anti-secret-way", "swift-clicks", "find-secret-ways",
            };
            static constexpr int kToggleCount = 8;
            std::vector<CCMenuItemToggler*> m_toggles;

            static std::string formatRowValue(NumberRow const& row) {
                if (row.isFloat) return fmt::format("{:g}", Mod::get()->getSettingValue<double>(row.key));
                return std::to_string(Mod::get()->getSettingValue<int64_t>(row.key));
            }

            void refreshTpsNote() {
                if (!m_tpsNote) return;
                std::string note;
                if (std::string const& problem = platform::stepCountProblem(); !problem.empty()) note = "TPS Bypass: " + problem;
                else if (tps_bypass::conflictDetected()) note = "TPS Bypass is off: " + tps_bypass::conflictReason();
                m_tpsNote->setString(note.c_str());
                m_tpsNote->setScale(std::min(.5f, 400.f / std::max(1.f, m_tpsNote->getContentSize().width)));
                m_tpsNote->setVisible(!note.empty());
            }

        public:
            // usual cocos create
            static SettingsPopup* create() {
                auto* popup = new SettingsPopup();
                if (popup->initSettings()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }

        protected:
            // compact layout within GD's 320pt logical height: 6 number rows, corner row, 2x4 toggle grid, note, reset
            bool initSettings() {
                if (!initWindow(420.f, 316.f, "Settings")) return false;
                m_rows = {
                        {"click-limit-second", 2.0, 60.0, 1.0, false},
                        {"click-limit-stint", 2.0, 240.0, 1.0, false},
                        {"max-presses-per-tick", 1.0, 5.0, 1.0, false},
                        {"search-beam", 100.0, 2400.0, 50.0, false},
                        {"search-time-limit", 0.0, 3600.0, 10.0, false},
                        {"tps-value", 10.0, 10000.0, 60.0, true},
                };
                char const* names[] = {"Max clicks per second", "Max click rate, 5+ in a row", "Max clicks per tick", "Beam (states per tick)", "Offline time budget (s, 0 = none)", "TPS (when TPS Bypass is on)"};
                for (size_t i = 0; i < m_rows.size(); ++i) {
                    float const y = 112.f - 20.5f * static_cast<float>(i);  // an input box is 20.4 high
                    auto* name = label(names[i], .34f);
                    name->setAnchorPoint({0.f, .5f});
                    m_mainLayer->addChildAtPosition(name, Anchor::Center, ccp(-192.f, y));

                    auto* minus = CCMenuItemSpriteExtra::create(buttonSprite("-", "GJ_button_04.png", .56f), this, menu_selector(SettingsPopup::onStep));
                    minus->setTag(static_cast<int>(i) * 2);
                    m_buttonMenu->addChildAtPosition(minus, Anchor::Center, ccp(64.f, y));

                    auto* input = TextInput::create(m_rows[i].isFloat ? 68.f : 60.f, "0", "bigFont.fnt");
                    input->setCommonFilter(m_rows[i].isFloat ? CommonFilter::UFloat : CommonFilter::Uint);
                    input->setMaxCharCount(m_rows[i].isFloat ? 8 : 4);
                    input->setScale(.68f);
                    input->setString(formatRowValue(m_rows[i]));
                    input->setCallback([this, i](std::string const& text) { this->onTyped(i, text); });
                    m_mainLayer->addChildAtPosition(input, Anchor::Center, ccp(116.f, y));
                    m_rows[i].input = input;
                    if (i < 3) addInfo(name, ccp(-192.f, y), menu_selector(SettingsPopup::onClickLimitsInfo));

                    auto* plus = CCMenuItemSpriteExtra::create(buttonSprite("+", "GJ_button_04.png", .56f), this, menu_selector(SettingsPopup::onStep));
                    plus->setTag(static_cast<int>(i) * 2 + 1);
                    m_buttonMenu->addChildAtPosition(plus, Anchor::Center, ccp(168.f, y));
                }

                float const cornerY = -11.f;
                auto* name = label("Bot info position", .34f);
                name->setAnchorPoint({0.f, .5f});
                m_mainLayer->addChildAtPosition(name, Anchor::Center, ccp(-192.f, cornerY));
                auto* prev = CCMenuItemSpriteExtra::create(buttonSprite("<", "GJ_button_04.png", .56f), this, menu_selector(SettingsPopup::onCorner));
                prev->setTag(-1);
                m_buttonMenu->addChildAtPosition(prev, Anchor::Center, ccp(64.f, cornerY));
                m_corner = label(kStatusCorners[Settings::get().statusCorner], .34f);
                m_mainLayer->addChildAtPosition(m_corner, Anchor::Center, ccp(116.f, cornerY));
                auto* next = CCMenuItemSpriteExtra::create(buttonSprite(">", "GJ_button_04.png", .56f), this, menu_selector(SettingsPopup::onCorner));
                next->setTag(1);
                m_buttonMenu->addChildAtPosition(next, Anchor::Center, ccp(168.f, cornerY));

                char const* toggleNames[] = {
                    "Auto reset (live)",
                    "Fastest search",
                    "TPS Bypass",
                    "Center clicks",
                    "Human clicks",
                    "Anti-secret-way",
                    "Swift clicks",
                    "Find secret ways",
                };
                for (int i = 0; i < kToggleCount; ++i) {
                    int const col = i % 2;
                    int const row = i / 2;
                    float const baseX = col == 0 ? -192.f : 10.f;
                    float const y = -32.f - 21.f * static_cast<float>(row);
                    auto* tName = label(toggleNames[i], .32f);
                    tName->setAnchorPoint({0.f, .5f});
                    tName->setScale(std::min(.32f, 152.f / std::max(1.f, tName->getContentSize().width)));
                    m_mainLayer->addChildAtPosition(tName, Anchor::Center, ccp(baseX, y));
                    auto* toggler = CCMenuItemToggler::createWithStandardSprites(
                            this, menu_selector(SettingsPopup::onToggle), .54f);
                    toggler->toggle(Mod::get()->getSettingValue<bool>(kToggleKeys[i]));
                    toggler->setTag(i);
                    m_buttonMenu->addChildAtPosition(toggler, Anchor::Center, ccp(baseX + 170.f, y));
                    m_toggles.push_back(toggler);

                    if (std::string_view(kToggleKeys[i]) == "anti-secret-way")
                        addInfo(tName, ccp(baseX, y), menu_selector(SettingsPopup::onAntiSecretInfo));
                    if (std::string_view(kToggleKeys[i]) == "swift-clicks")
                        addInfo(tName, ccp(baseX, y), menu_selector(SettingsPopup::onSwiftInfo));
                    if (std::string_view(kToggleKeys[i]) == "find-secret-ways")
                        addInfo(tName, ccp(baseX, y), menu_selector(SettingsPopup::onFindSecretInfo));
                }

                m_tpsNote = CCLabelBMFont::create("", "chatFont.fnt");
                m_tpsNote->setColor({255, 160, 90});
                m_mainLayer->addChildAtPosition(m_tpsNote, Anchor::Center, ccp(0.f, -109.f));
                refreshTpsNote();

                auto* reset = CCMenuItemSpriteExtra::create(buttonSprite("Reset to defaults", "GJ_button_06.png", .62f), this, menu_selector(SettingsPopup::onReset));
                m_buttonMenu->addChildAtPosition(reset, Anchor::Bottom, ccp(0.f, 24.f));
                return true;
            }

            // clamps and saves the value, then shows it
            void setValue(size_t index, double value) {
                auto& row = m_rows[index];
                if (!std::isfinite(value)) value = row.min;
                value = std::clamp(value, row.min, row.max);
                if (row.isFloat) {
                    Mod::get()->setSettingValue<double>(row.key, value);
                    row.input->setString(fmt::format("{:g}", value));
                } else {
                    int64_t const iv = static_cast<int64_t>(std::llround(value));
                    Mod::get()->setSettingValue<int64_t>(row.key, iv);
                    row.input->setString(std::to_string(iv));
                }
                refreshTpsNote();
            }

            // (i) button just right of a name placed at pos
            void addInfo(CCLabelBMFont* name, CCPoint pos, SEL_MenuHandler onClick) {
                auto* icon = CCSprite::createWithSpriteFrameName("GJ_infoIcon_001.png");
                icon->setScale(.45f);
                auto* info = CCMenuItemSpriteExtra::create(icon, this, onClick);
                m_buttonMenu->addChildAtPosition(info, Anchor::Center, pos + ccp(name->getScaledContentSize().width + 9.f, 0.f));
            }

            void onAntiSecretInfo(CCObject*) { showAntiSecretInfo(); }
            void onSwiftInfo(CCObject*) { showSwiftInfo(); }
            void onFindSecretInfo(CCObject*) { showFindSecretInfo(); }
            void onClickLimitsInfo(CCObject*) { showClickLimitsInfo(); }

            // - or + button
            void onStep(CCObject* sender) {
                int const tag = sender->getTag();
                size_t const i = static_cast<size_t>(tag / 2);
                if (i >= m_rows.size()) return;
                double const current = m_rows[i].isFloat
                    ? Mod::get()->getSettingValue<double>(m_rows[i].key)
                    : static_cast<double>(Mod::get()->getSettingValue<int64_t>(m_rows[i].key));
                setValue(i, current + (tag % 2 ? m_rows[i].step : -m_rows[i].step));
            }

            // saves a typed value only if it's in range, onClose fixes the rest
            void onTyped(size_t index, std::string const& text) {
                if (text.empty() || text.size() > 10) return;
                if (m_rows[index].isFloat) {
                    char* end = nullptr;
                    double const value = std::strtod(text.c_str(), &end);
                    if (end != text.c_str() && std::isfinite(value) && value >= m_rows[index].min && value <= m_rows[index].max) {
                        Mod::get()->setSettingValue<double>(m_rows[index].key, value);
                        refreshTpsNote();
                    }
                    return;
                }
                int const value = std::atoi(text.c_str());
                if (value >= static_cast<int>(m_rows[index].min) && value <= static_cast<int>(m_rows[index].max)) {
                    Mod::get()->setSettingValue<int64_t>(m_rows[index].key, value);
                }
            }

            // the toggler state flips after this callback, hence the !
            void onToggle(CCObject* sender) {
                int const i = sender->getTag();
                if (i < 0 || i >= kToggleCount) return;
                bool const on = !static_cast<CCMenuItemToggler*>(sender)->isToggled();
                Mod::get()->setSettingValue<bool>(kToggleKeys[i], on);
                Settings::get().reload();
                // turning on one of the two secret way options turned the other one off
                for (int k = 0; k < kToggleCount; ++k)
                    if (k != i) m_toggles[static_cast<size_t>(k)]->toggle(Mod::get()->getSettingValue<bool>(kToggleKeys[k]));
                for (auto* w : windows()) w->refreshSettings();
                refreshTpsNote();
            }

            // next or previous corner, wraps around
            void onCorner(CCObject* sender) {
                int const corner = (Settings::get().statusCorner + sender->getTag() + 4) % 4;
                Mod::get()->setSettingValue<std::string>("status-position", kStatusCorners[corner]);
                m_corner->setString(kStatusCorners[corner]);
            }

            // resets the settings and shows the new values
            void onReset(CCObject*) {
                resetSettingsToDefaults();
                for (auto& row : m_rows) {
                    row.input->setString(formatRowValue(row));
                }
                m_corner->setString(kStatusCorners[Settings::get().statusCorner]);
                for (size_t i = 0; i < m_toggles.size(); ++i)
                    m_toggles[i]->toggle(Mod::get()->getSettingValue<bool>(kToggleKeys[i]));
                for (auto* w : windows()) w->refreshSettings();
                refreshTpsNote();
                Notification::create("Laplace: settings reset to defaults", NotificationIcon::Success)
                        ->show();
            }

        public:
            // out of range typed values get clamped
            void onClose(CCObject* sender) override {
                for (size_t i = 0; i < m_rows.size(); ++i) {
                    std::string const raw(m_rows[i].input->getString());
                    if (m_rows[i].isFloat) {
                        char* end = nullptr;
                        double const value = std::strtod(raw.c_str(), &end);
                        if (end == raw.c_str() || !std::isfinite(value) || value < m_rows[i].min || value > m_rows[i].max)
                            setValue(i, value);
                    } else {
                        int const value = std::atoi(raw.c_str());
                        if (value < static_cast<int>(m_rows[i].min) || value > static_cast<int>(m_rows[i].max))
                            setValue(i, static_cast<double>(value));
                    }
                }
                Window::onClose(sender);
            }
        };

        class KeysPopup : public Window {
            std::vector<ButtonSprite*> m_keys;
            int m_capture = -1;

        public:
            // usual cocos create
            static KeysPopup* create() {
                auto* popup = new KeysPopup();
                if (popup->initKeys()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }

        protected:
            // one row per action
            bool initKeys() {
                if (!initWindow(340.f, 300.f, "Keys")) return false;
                int const count = static_cast<int>(Action::Count);
                for (int i = 0; i < count; ++i) {
                    float const y = 94.f - 24.f * static_cast<float>(i);
                    auto* name = label(actionLabel(static_cast<Action>(i)), .38f);
                    name->setAnchorPoint({0.f, .5f});
                    m_mainLayer->addChildAtPosition(name, Anchor::Center, ccp(-150.f, y));
                    name->setScale(std::min(.38f, 220.f / std::max(1.f, name->getContentSize().width)));
                    auto* sprite = buttonSprite(keyName(static_cast<Action>(i)).c_str(), "GJ_button_04.png", .55f);
                    auto* button = CCMenuItemSpriteExtra::create(sprite, this, menu_selector(KeysPopup::onKey));
                    button->setTag(i);
                    m_buttonMenu->addChildAtPosition(button, Anchor::Center, ccp(115.f, y));
                    m_keys.push_back(sprite);
                }
                auto* hint = textArea("Click a key, then press the new one. Esc: cancel. Delete: no key.", .5f, 290.f, kGray);
                m_mainLayer->addChildAtPosition(hint, Anchor::Bottom, ccp(0.f, 58.f));
                auto* reset = CCMenuItemSpriteExtra::create(buttonSprite("Reset keys", "GJ_button_06.png", .6f), this, menu_selector(KeysPopup::onReset));
                m_buttonMenu->addChildAtPosition(reset, Anchor::Bottom, ccp(0.f, 26.f));
                return true;
            }

            // shows the current keys
            void refresh() {
                for (size_t i = 0; i < m_keys.size(); ++i) {
                    m_keys[i]->setString(keyName(static_cast<Action>(i)).c_str());
                }
            }

            // stops waiting for a key
            void stopCapture() {
                m_capture = -1;
                s_capturing = false;
                refresh();
            }

            // starts waiting for a key
            void onKey(CCObject* sender) {
                if (m_capture >= 0) stopCapture();
                m_capture = sender->getTag();
                s_capturing = true;
                m_keys[static_cast<size_t>(m_capture)]->setString("Press a key...");
            }

            // resets every key
            void onReset(CCObject*) {
                stopCapture();
                resetKeysToDefaults();
                refresh();
            }

            // keys that can't be bound alone
            static bool isModifier(enumKeyCodes key) {
                switch (key) {
                case KEY_Shift:
                case KEY_Control:
                case KEY_Alt:
                case KEY_LeftShift:
                case KEY_RightShift:
                case KEY_LeftControl:
                case KEY_RightControl:
                case KEY_LeftMenu:
                case KEY_RightMenu:
                case KEY_LeftWindowsKey:
                case KEY_RightWindowsKey:
                case KEY_CapsLock:
                case KEY_None:
                    return true;
                default:
                    return false;
                }
            }

        public:
            // while waiting: esc cancels, delete or backspace unbinds, any other key (with modifiers) binds
            void keyDown(enumKeyCodes key, double time) override {
                if (m_capture < 0) return Popup::keyDown(key, time);
                if (key == KEY_Escape) return stopCapture();
                if (isModifier(key)) return;
                auto const action = static_cast<Action>(m_capture);
                std::vector<Keybind> value;
                if (key != KEY_Delete && key != KEY_Backspace) {
                    auto* dispatcher = CCKeyboardDispatcher::get();
                    KeyboardModifier modifiers = KeyboardModifier::None;
                    if (dispatcher->getShiftKeyPressed()) modifiers |= KeyboardModifier::Shift;
                    if (dispatcher->getControlKeyPressed()) modifiers |= KeyboardModifier::Control;
                    if (dispatcher->getAltKeyPressed()) modifiers |= KeyboardModifier::Alt;
                    Keybind const keybind(key, modifiers);
                    value.push_back(keybind);
                    for (int i = 0; i < static_cast<int>(Action::Count); ++i) {
                        if (i == m_capture) continue;
                        auto const other = Mod::get()->getSettingValue<std::vector<Keybind>>(
                                actionSettingKey(static_cast<Action>(i)));
                        if (std::find(other.begin(), other.end(), keybind) != other.end()) {
                            Notification::create(fmt::format("Laplace: {} is also the key of \"{}\"", keybind.toString(), actionLabel(static_cast<Action>(i))), NotificationIcon::Warning, 3.f) ->show();
                        }
                    }
                }
                if (auto setting = geode::cast::typeinfo_pointer_cast<KeybindSettingV3>(Mod::get()->getSetting(actionSettingKey(action))))
                    setting->setValue(value);
                refreshKeyNames();
                stopCapture();
            }

            // esc cancels the capture instead of closing
            void keyBackClicked() override {
                if (m_capture >= 0) return stopCapture();
                Popup::keyBackClicked();
            }

            // cancels a capture before closing
            void onClose(CCObject* sender) override {
                m_capture = -1;
                s_capturing = false;
                Window::onClose(sender);
                for (auto* window : windows()) window->refreshKeys();
            }
        };

        class MacrosPopup : public Window {
            static constexpr int kPerPage = 5;
            std::vector<std::filesystem::path> m_files;
            int m_page = 0;
            std::vector<CCNode*> m_rowNodes;
            CCLabelBMFont* m_pageLabel = nullptr;
            SimpleTextArea* m_info = nullptr;

        public:
            // usual cocos create
            static MacrosPopup* create() {
                auto* popup = new MacrosPopup();
                if (popup->initMacros()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }

        protected:
            // page arrows, info line and open folder button
            bool initMacros() {
                if (!initWindow(380.f, 270.f, "Load a macro")) return false;
                m_files = macroFiles();

                if (auto* prevSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_03_001.png")) {
                    prevSpr->setScale(.6f);
                    auto* prev = CCMenuItemSpriteExtra::create(prevSpr, this, menu_selector(MacrosPopup::onPage));
                    prev->setTag(-1);
                    prev->setID("previous-page"_spr);
                    m_buttonMenu->addChildAtPosition(prev, Anchor::Left, ccp(-6.f, 0.f));
                }
                if (auto* nextSpr = CCSprite::createWithSpriteFrameName("GJ_arrow_03_001.png")) {
                    nextSpr->setFlipX(true);
                    nextSpr->setScale(.6f);
                    auto* next = CCMenuItemSpriteExtra::create(nextSpr, this, menu_selector(MacrosPopup::onPage));
                    next->setTag(1);
                    next->setID("next-page"_spr);
                    m_buttonMenu->addChildAtPosition(next, Anchor::Right, ccp(6.f, 0.f));
                }

                m_pageLabel = label("", .35f, {200, 200, 200});
                m_mainLayer->addChildAtPosition(m_pageLabel, Anchor::Bottom, ccp(0.f, 66.f));
                m_info = textArea("", .55f, 340.f, kGray);
                m_mainLayer->addChildAtPosition(m_info, Anchor::Bottom, ccp(0.f, 48.f));

                auto* folder = CCMenuItemSpriteExtra::create(buttonSprite("Open folder", "GJ_button_04.png", .6f), this, menu_selector(MacrosPopup::onFolder));
                m_buttonMenu->addChildAtPosition(folder, Anchor::Bottom, ccp(0.f, 22.f));

                build();
                return true;
            }

            // rebuilds the rows of the current page
            void build() {
                for (auto* node : m_rowNodes) node->removeFromParent();
                m_rowNodes.clear();
                int const pages = std::max(1, (static_cast<int>(m_files.size()) + kPerPage - 1) / kPerPage);
                m_page = std::clamp(m_page, 0, pages - 1);
                m_pageLabel->setString(fmt::format("Page {} / {}", m_page + 1, pages).c_str());
                if (m_files.empty()) {
                    m_info->setText(
                            "No macros yet. Each level solved by the bot is saved here, and Save adds the current "
                            "macro.");
                    return;
                }
                m_info->setText("Play starts the macro in the level you are in.");
                m_info->setColor(kGray);
                for (int k = 0; k < kPerPage; ++k) {
                    int const index = m_page * kPerPage + k;
                    if (index >= static_cast<int>(m_files.size())) break;
                    float const y = 68.f - 30.f * static_cast<float>(k);
                    auto* name = CCLabelBMFont::create(macroDisplayName(m_files[static_cast<size_t>(index)]).c_str(), "chatFont.fnt");
                    name->setScale(std::min(.7f, 270.f / std::max(1.f, name->getContentSize().width)));
                    name->setAnchorPoint({0.f, .5f});
                    m_mainLayer->addChildAtPosition(name, Anchor::Center, ccp(-160.f, y));
                    auto* play = CCMenuItemSpriteExtra::create(buttonSprite("Play", "GJ_button_01.png", .55f), this, menu_selector(MacrosPopup::onPlay));
                    play->setTag(index);
                    m_buttonMenu->addChildAtPosition(play, Anchor::Center, ccp(140.f, y));
                    m_rowNodes.push_back(name);
                    m_rowNodes.push_back(play);
                }
            }

            // tag is -1 or 1, build clamps the page
            void onPage(CCObject* sender) {
                m_page += sender->getTag();
                build();
            }

            // opens the macros folder, creates it if needed
            void onFolder(CCObject*) {
                std::error_code error;
                std::filesystem::create_directories(macrosDir(), error);
                file::openFolder(ap::geodePath(macrosDir()));
            }

            // loads the macro and plays it once the menu is closed
            void onPlay(CCObject* sender) {
                size_t const index = static_cast<size_t>(sender->getTag());
                if (index >= m_files.size()) return;
                if (!PlayLayer::get()) {
                    m_info->setText("Open the level first, then play its macro from here.");
                    m_info->setColor(kRed);
                    return;
                }
                auto result = importGDR(m_files[index]);
                if (result.isErr()) {
                    m_info->setText(fmt::format("Can't play this macro: {}.", result.unwrapErr()));
                    m_info->setColor(kRed);
                    return;
                }
                auto file = std::move(result).unwrap();
                closeAll();
                geode::queueInMainThread([file = std::move(file)] { actions::playFile(file); });
            }
        };

        // progress of the long search, with one button to start, resume or stop it
        class LongSearchPopup : public Window {
            SimpleTextArea* m_status = nullptr;
            ButtonSprite* m_buttonText = nullptr;
            bool m_shownRunning = false;

        public:
            // usual cocos create
            static LongSearchPopup* create() {
                auto* popup = new LongSearchPopup();
                if (popup->initLongSearch()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }

        protected:
            bool initLongSearch() {
                if (!initWindow(340.f, 180.f, "Long search")) return false;
                m_status = textArea("", .6f, 300.f);
                m_mainLayer->addChildAtPosition(m_status, Anchor::Center, ccp(0.f, 10.f));
                m_buttonText = ButtonSprite::create("Resume", 90, true, "goldFont.fnt", "GJ_button_01.png", 28.f, .7f);
                auto* button = CCMenuItemSpriteExtra::create(m_buttonText, this, menu_selector(LongSearchPopup::onToggle));
                m_buttonMenu->addChildAtPosition(button, Anchor::Bottom, ccp(0.f, 28.f));
                showButton();
                refresh(0.f);
                this->schedule(schedule_selector(LongSearchPopup::refresh), .5f);
                return true;
            }

            void showButton() {
                m_shownRunning = LongSearch::get().running();
                m_buttonText->setString(m_shownRunning ? "Stop" : LongSearch::hasSaved() ? "Resume" : "Start");
            }

            void refresh(float) {
                m_status->setText(LongSearch::get().statusText());
                if (m_shownRunning != LongSearch::get().running()) showButton();
            }

            void onToggle(CCObject*) {
                auto& search = LongSearch::get();
                std::string why;
                bool const started = !search.running() && search.start(PlayLayer::get(), why);
                if (!started && why.empty()) search.stop();
                showButton();
                refresh(0.f);
                if (!why.empty()) m_status->setText(why);
            }
        };

        // opens a web page from the menu
        void openLink(char const* url) { geode::utils::web::openLinkInBrowser(url); }

        // button of a fixed width, so the two buttons of a section fill it
        ButtonSprite* wideButton(char const* text, char const* background) {
            auto* sprite = ButtonSprite::create(text, 76, true, "goldFont.fnt", background, 28.f, .7f);
            sprite->setScale(.95f);
            return sprite;
        }

        // the key's name, plain and bright, in the room left of the text after it
        void setKeycap(CCLabelBMFont* text, std::string const& key) {
            text->setString(key.c_str());
            text->setScale(std::min(.42f, 27.f / std::max(1.f, text->getContentSize().width)));
        }

        CCLabelBMFont* keycap(std::string const& key) {
            auto* text = CCLabelBMFont::create("", "goldFont.fnt");
            setKeycap(text, key);
            return text;
        }

        // logo from the mod's resources, scaled to a size in points
        CCSprite* logo(char const* file, float size) {
            auto* sprite = CCSprite::create(file);
            if (sprite && sprite->getContentSize().width > 0.f) sprite->setScale(size / sprite->getContentSize().width);
            return sprite;
        }

        class MenuPopup : public Window {
            SimpleTextArea* m_info = nullptr;
            std::vector<std::pair<CCLabelBMFont*, Action>> m_keycaps;
            std::vector<std::pair<CCMenuItemToggler*, bool Settings::*>> m_settingChecks;

        public:
            // usual cocos create
            static MenuPopup* create() {
                auto* popup = new MenuPopup();
                if (popup->initMenu()) {
                    popup->autorelease();
                    return popup;
                }
                delete popup;
                return nullptr;
            }

        protected:
            enum Check { ShowPath, ShowInfo, SafeMode, AntiSecretWay, FindSecretWays, HumanClicks, Record, Play, SaveOnDeath };

            // checkbox of a setting, kept in sync with it
            float addCheck(Check check, char const* text, bool Settings::* setting, CCPoint pos) {
                return addCheck(check, text, Settings::get().*setting, pos, setting);
            }

            // checkbox with its text, in a section; 16.5 high, the distance of two rows
            float addCheck(Check check, char const* text, bool on, CCPoint pos, bool Settings::* setting = nullptr) {
                auto* toggler = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(MenuPopup::onCheck), .47f);
                toggler->toggle(on);
                toggler->setTag(check);
                m_buttonMenu->addChildAtPosition(toggler, Anchor::Center, pos);
                if (setting) m_settingChecks.emplace_back(toggler, setting);
                auto* name = label(text, .32f);
                name->setAnchorPoint({0.f, .5f});
                name->setScale(std::min(.32f, 152.f / std::max(1.f, name->getContentSize().width)));
                m_mainLayer->addChildAtPosition(name, Anchor::Center, pos + ccp(15.f, 0.f));
                return 15.f + name->getScaledContentSize().width;
            }

            // (i) button just right of a checkbox's text or a button
            void addInfo(CCPoint pos, cocos2d::SEL_MenuHandler action) {
                auto* icon = CCSprite::createWithSpriteFrameName("GJ_infoIcon_001.png");
                icon->setScale(.45f);
                auto* button = CCMenuItemSpriteExtra::create(icon, this, action);
                m_buttonMenu->addChildAtPosition(button, Anchor::Center, pos);
            }

            void onAntiSecretInfo(CCObject*) { showAntiSecretInfo(); }
            void onFindSecretInfo(CCObject*) { showFindSecretInfo(); }
            void onLongSearchInfo(CCObject*) { showLongSearchInfo(); }

            // section title
            void addHeader(char const* text, CCPoint pos) {
                auto* title = CCLabelBMFont::create(text, "goldFont.fnt");
                title->setScale(.6f);
                m_mainLayer->addChildAtPosition(title, Anchor::Center, pos);
            }

            // builds the main menu window
            bool initMenu() {
                if (!initWindow(440.f, 318.f, "Laplace")) return false;
                if (auto* discordLogo = logo("discord.png"_spr, 32.f)) {
                    auto* discord = CCMenuItemSpriteExtra::create(discordLogo, this, menu_selector(MenuPopup::onDiscord));
                    discord->setID("discord"_spr);
                    m_buttonMenu->addChildAtPosition(discord, Anchor::TopRight, ccp(-26.f, -25.f));
                }

                m_info = textArea(infoText(), .5f, 380.f, kGray);
                m_mainLayer->addChildAtPosition(m_info, Anchor::Top, ccp(0.f, -38.f));

                CCPoint const left{-108.f, 0.f};
                m_mainLayer->addChildAtPosition(panel(204.f, 218.f), Anchor::Center, left);
                addHeader("Pathing Tool", left + ccp(0.f, 93.f));
                m_mainLayer->addChildAtPosition(panel(190.f, 48.f, 110), Anchor::Center, left + ccp(0.f, 57.f));
                Action const actionsShown[] = {Action::Live, Action::Edit, Action::Offline};
                for (int i = 0; i < 3; ++i) {
                    float const y = 71.f - 14.f * static_cast<float>(i);
                    auto* cap = keycap(keyName(actionsShown[i]));
                    m_keycaps.emplace_back(cap, actionsShown[i]);
                    cap->setAnchorPoint({0.f, .5f});
                    m_mainLayer->addChildAtPosition(cap, Anchor::Center, left + ccp(-88.f, y));
                    auto* line = CCLabelBMFont::create(actionLabel(actionsShown[i]), "chatFont.fnt");
                    line->setAnchorPoint({0.f, .5f});
                    line->setScale(std::min(.5f, 140.f / std::max(1.f, line->getContentSize().width)));
                    line->setColor({255, 233, 194});
                    m_mainLayer->addChildAtPosition(line, Anchor::Center, left + ccp(-58.f, y));
                }
                addCheck(ShowPath, "Show path", &Settings::overlay, left + ccp(-80.f, 22.f));
                addCheck(ShowInfo, "Show info", &Settings::showStatus, left + ccp(15.f, 22.f));
                addCheck(SafeMode, "Safe mode", &Settings::safeMode, left + ccp(-80.f, 5.5f));
                float const antiSecretEnd = addCheck(AntiSecretWay, "Anti-secret-way", &Settings::antiSecretWay,
                                                     left + ccp(-80.f, -11.f));
                addInfo(left + ccp(-80.f + antiSecretEnd + 9.f, -11.f), menu_selector(MenuPopup::onAntiSecretInfo));
                float const findSecretEnd = addCheck(FindSecretWays, "Find secret ways", &Settings::findSecretWays,
                                                     left + ccp(-80.f, -27.5f));
                addInfo(left + ccp(-80.f + findSecretEnd + 9.f, -27.5f), menu_selector(MenuPopup::onFindSecretInfo));
                addCheck(HumanClicks, "Human clicks", &Settings::humanClicks, left + ccp(-80.f, -44.f));
                auto* longSearch = CCMenuItemSpriteExtra::create(buttonSprite("Long search", "GJ_button_01.png", .5f), this, menu_selector(MenuPopup::onLongSearch));
                m_buttonMenu->addChildAtPosition(longSearch, Anchor::Center, left + ccp(0.f, -63.f));
                addInfo(left + ccp(longSearch->getContentSize().width / 2.f + 11.f, -63.f), menu_selector(MenuPopup::onLongSearchInfo));
                auto* keys = CCMenuItemSpriteExtra::create(wideButton("Keys", "GJ_button_04.png"), this, menu_selector(MenuPopup::onKeys));
                m_buttonMenu->addChildAtPosition(keys, Anchor::Center, left + ccp(-47.f, -89.f));
                auto* settings = CCMenuItemSpriteExtra::create(wideButton("Settings", "GJ_button_04.png"), this, menu_selector(MenuPopup::onSettings));
                m_buttonMenu->addChildAtPosition(settings, Anchor::Center, left + ccp(47.f, -89.f));

                CCPoint const right{108.f, 0.f};
                m_mainLayer->addChildAtPosition(panel(204.f, 218.f), Anchor::Center, right);
                addHeader("Macro", right + ccp(0.f, 93.f));
                m_mainLayer->addChildAtPosition(panel(190.f, 48.f, 110), Anchor::Center, right + ccp(0.f, 57.f));
                auto* caption = CCLabelBMFont::create("CURRENT MACRO", "chatFont.fnt");
                caption->setScale(.42f);
                caption->setColor({232, 199, 156});
                caption->setAnchorPoint({0.f, .5f});
                m_mainLayer->addChildAtPosition(caption, Anchor::Center, right + ccp(-88.f, 72.f));
                auto* current = textArea(currentMacroText(), .48f, 176.f, {255, 233, 194, 255});
                m_mainLayer->addChildAtPosition(current, Anchor::Center, right + ccp(0.f, 51.f));
                addCheck(Record, "Record my inputs", InputRecorder::get().enabled(), right + ccp(-80.f, 20.f));
                float const playEnd = addCheck(Play, "Play", actions::playing(), right + ccp(-80.f, 0.f));
                auto* playKey = keycap(keyName(Action::Play));
                m_keycaps.emplace_back(playKey, Action::Play);
                playKey->setAnchorPoint({0.f, .5f});
                m_mainLayer->addChildAtPosition(playKey, Anchor::Center, right + ccp(-80.f + playEnd + 6.f, 0.f));
                addCheck(SaveOnDeath, "Save on death", &Settings::saveOnDeath, right + ccp(-80.f, -20.f));
                auto* load = CCMenuItemSpriteExtra::create(wideButton("Load", "GJ_button_01.png"), this, menu_selector(MenuPopup::onLoad));
                m_buttonMenu->addChildAtPosition(load, Anchor::Center, right + ccp(-47.f, -89.f));
                auto* save = CCMenuItemSpriteExtra::create(wideButton("Save", "GJ_button_01.png"), this, menu_selector(MenuPopup::onSave));
                m_buttonMenu->addChildAtPosition(save, Anchor::Center, right + ccp(47.f, -89.f));

                auto* band = CCNode::create();
                band->setContentSize({330.f, 34.f});
                band->setAnchorPoint({.5f, .5f});
                auto* bandBack = CCScale9Sprite::create("GJ_square02.png");
                bandBack->setContentSize({330.f, 34.f});
                bandBack->setColor({41, 171, 224});
                bandBack->setPosition({165.f, 17.f});
                band->addChild(bandBack);
                if (auto* kofiLogo = logo("kofi.png"_spr, 22.f)) {
                    kofiLogo->setPosition({24.f, 17.f});
                    band->addChild(kofiLogo);
                }
                auto* phrase = CCLabelBMFont::create("This bot runs on coffee. Keep it brewing!", "bigFont.fnt");
                phrase->setScale(std::min(.36f, 270.f / std::max(1.f, phrase->getContentSize().width)));
                phrase->setPosition({185.f, 22.f});
                band->addChild(phrase);
                auto* tip =
                        CCLabelBMFont::create("Fork of APT by aliaky. Tip the original creator on Ko-fi!", "chatFont.fnt");
                tip->setScale(.45f);
                tip->setPosition({185.f, 9.f});
                band->addChild(tip);
                auto* kofi = CCMenuItemSpriteExtra::create(band, this, menu_selector(MenuPopup::onKofi));
                kofi->setID("ko-fi"_spr);
                m_buttonMenu->addChildAtPosition(kofi, Anchor::Bottom, ccp(0.f, 22.f));
                return true;
            }

            // shows the keys chosen in the keys window
            void refreshKeys() override {
                for (auto const& [cap, action] : m_keycaps) setKeycap(cap, keyName(action));
            }

            // keeps the checkboxes in sync when SettingsPopup changes or resets settings
            void refreshSettings() override {
                for (auto const& [toggler, setting] : m_settingChecks) toggler->toggle(Settings::get().*setting);
            }

            // one of the two secret way options turned the other one off
            void refreshOthers(CCObject* clicked) {
                for (auto const& [toggler, setting] : m_settingChecks)
                    if (toggler != clicked) toggler->toggle(Settings::get().*setting);
            }

            // level name
            static std::string infoText() {
                if (auto* pl = PlayLayer::get(); pl && pl->m_level)
                    return fmt::format("Level: {}", std::string(pl->m_level->m_levelName));
                return "Open a level to use the bot.";
            }

            // toggles an option from its checkbox (the state flips after this callback)
            void onCheck(CCObject* sender) {
                bool const on = !static_cast<CCMenuItemToggler*>(sender)->isToggled();
                switch (sender->getTag()) {
                case ShowPath:
                    Mod::get()->setSettingValue<bool>("overlay", on);
                    break;
                case ShowInfo:
                    Mod::get()->setSettingValue<bool>("show-status", on);
                    break;
                case SafeMode:
                    Mod::get()->setSettingValue<bool>("safe-mode", on);
                    break;
                case AntiSecretWay:
                    Mod::get()->setSettingValue<bool>("anti-secret-way", on);
                    Settings::get().reload();
                    refreshOthers(sender);
                    break;
                case FindSecretWays:
                    Mod::get()->setSettingValue<bool>("find-secret-ways", on);
                    Settings::get().reload();
                    refreshOthers(sender);
                    break;
                case HumanClicks:
                    Mod::get()->setSettingValue<bool>("human-clicks", on);
                    Settings::get().reload();
                    break;
                case SaveOnDeath:
                    Mod::get()->setSettingValue<bool>("save-on-death", on);
                    break;
                case Record:
                    InputRecorder::get().setEnabled(on);
                    break;
                case Play: {
                    if (on == actions::playing()) break;
                    if (!PlayLayer::get()) {
                        m_info->setText("Open the level first, then play its macro.");
                        m_info->setColor(kRed);
                        break;
                    }
                    closeAll();
                    geode::queueInMainThread([] { actions::play(); });
                    break;
                }
                default:
                    break;
                }
            }

            // opens the macros list
            void onLoad(CCObject*) {
                if (auto* popup = MacrosPopup::create()) popup->show();
            }

            // saves the last macro found
            void onSave(CCObject*) {
                if (!PlayLayer::get()) {
                    m_info->setText("Open the level first: the macro is saved with its name.");
                    m_info->setColor(kRed);
                    return;
                }
                actions::exportMacro();
            }

            void onLongSearch(CCObject*) {
                if (auto* popup = LongSearchPopup::create()) popup->show();
            }

            void onSettings(CCObject*) {
                if (auto* popup = SettingsPopup::create()) popup->show();
            }

            // opens the key bindings
            void onKeys(CCObject*) {
                if (auto* popup = KeysPopup::create()) popup->show();
            }

            // opens the Discord link
            void onDiscord(CCObject*) { openLink("https://discord.gg/S4QzXYf65G"); }

            // opens the Ko-fi link
            void onKofi(CCObject*) { openLink("https://ko-fi.com/aliaky"); }
        };

    }

    // true if a menu window is open
    bool menuOpen() { return !windows().empty(); }

    // closes the top window, or opens the menu and pauses the level
    void toggleMenu() {
        if (s_capturing) return;
        if (!windows().empty()) {
            windows().back()->onClose(nullptr);
            return;
        }
        pauseLevel();
        if constexpr (platform::kTouch) {
            showTouchMenu();
        } else if (auto* popup = MenuPopup::create()) {
            popup->show();
        }
    }

}
