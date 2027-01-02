// Draws the secret ways as icons with a trail and where they start, one color each.

#include "ghosts.hpp"

#include "engine.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>

using namespace geode::prelude;

namespace ap {

    namespace {
        constexpr std::array<ccColor3B, 8> kColors{{{255, 90, 90}, {80, 190, 255}, {255, 205, 60}, {200, 120, 255},
                                                    {90, 235, 150}, {255, 140, 40}, {255, 120, 205}, {130, 240, 240}}};
        constexpr double kTrailSeconds = 0.5;
        constexpr double kFadeSeconds = 0.3;
        constexpr float kOpacity = 210.f;

        struct Ghost {
            std::array<SimplePlayer*, 2> icons{};
            std::array<int, 2> modes{-1, -1};
            CCDrawNode* trail = nullptr;
            CCLabelBMFont* label = nullptr;
        };
        CCNode* s_root = nullptr;
        secret_report::Ghosts s_shown;
        std::map<size_t, Ghost> s_ghosts;  // those in the level now, by index

        void setFrame(SimplePlayer* icon, sim::SecretGhost::Mode mode) {
            auto* const gm = GameManager::sharedState();
            using Shown = sim::SecretGhost;
            switch (mode) {
            case Shown::Ship: return icon->updatePlayerFrame(gm->getPlayerShip(), IconType::Ship);
            case Shown::Ball: return icon->updatePlayerFrame(gm->getPlayerBall(), IconType::Ball);
            case Shown::Ufo: return icon->updatePlayerFrame(gm->getPlayerBird(), IconType::Ufo);
            case Shown::Wave: return icon->updatePlayerFrame(gm->getPlayerDart(), IconType::Wave);
            case Shown::Robot: return icon->updatePlayerFrame(gm->getPlayerRobot(), IconType::Robot);
            case Shown::Spider: return icon->updatePlayerFrame(gm->getPlayerSpider(), IconType::Spider);
            case Shown::Swing: return icon->updatePlayerFrame(gm->getPlayerSwing(), IconType::Swing);
            case Shown::Cube: break;
            }
            icon->updatePlayerFrame(gm->getPlayerFrame(), IconType::Cube);
        }

        void remove(Ghost& ghost) {
            for (auto* icon : ghost.icons)
                if (icon) icon->removeFromParent();
            if (ghost.trail) ghost.trail->removeFromParent();
            if (ghost.label) ghost.label->removeFromParent();
        }

        void hideAll() {
            for (auto& [i, ghost] : s_ghosts) remove(ghost);
            s_ghosts.clear();
            s_shown.reset();
        }

        void draw(Ghost& ghost, sim::SecretGhost const& way, size_t index, size_t at, double tps) {
            ccColor3B const color = kColors[index % kColors.size()];
            float const left = static_cast<float>(static_cast<double>(way.poses.size() - at) / (kFadeSeconds * tps));
            float const fade = std::clamp(left, 0.f, 1.f);
            if (!ghost.trail) {
                ghost.trail = CCDrawNode::create();
                ghost.trail->setBlendFunc({GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA});
                s_root->addChild(ghost.trail, 0);
                ghost.label = CCLabelBMFont::create(fmt::format("{:.1f}%", way.from).c_str(), "bigFont.fnt");
                ghost.label->setScale(0.28f);
                ghost.label->setColor(color);
                s_root->addChild(ghost.label, 2);
            }
            auto const& poses = way.poses[at];
            for (size_t who = 0; who < 2; ++who) {
                auto const& pose = poses[who];
                auto*& icon = ghost.icons[who];
                if (!icon && pose.there) {
                    icon = SimplePlayer::create(0);
                    s_root->addChild(icon, 1);
                }
                if (!icon) continue;
                icon->setVisible(pose.there);
                if (!pose.there) continue;
                if (ghost.modes[who] != pose.mode) {
                    ghost.modes[who] = pose.mode;
                    setFrame(icon, pose.mode);
                    icon->setColors(color, {255, 255, 255});
                }
                float const size = pose.mini ? 0.6f : 1.f;
                icon->setPosition({pose.x, pose.y});
                icon->setRotation(pose.rotation);
                icon->setScaleX(pose.left ? -size : size);
                icon->setScaleY(pose.flipped ? -size : size);
                icon->setOpacity(static_cast<GLubyte>(kOpacity * fade));
            }
            ghost.label->setPosition({poses[0].x, poses[0].y + 24.f});
            ghost.label->setOpacity(static_cast<GLubyte>(kOpacity * fade));

            ghost.trail->clear();
            size_t const length = static_cast<size_t>(kTrailSeconds * tps);
            size_t const step = std::max<size_t>(1, static_cast<size_t>(tps / 120.0));
            for (size_t k = at > length ? at - length : 0; k + step <= at; k += step) {
                float const alpha = 0.7f * fade * (1.f - static_cast<float>(at - k) / static_cast<float>(length + 1));
                for (size_t who = 0; who < 2; ++who) {
                    auto const& a = way.poses[k][who];
                    auto const& b = way.poses[k + step][who];
                    // not across a teleport
                    if (!a.there || !b.there || std::fabs(a.x - b.x) + std::fabs(a.y - b.y) > 40.f) continue;
                    ghost.trail->drawSegment({a.x, a.y}, {b.x, b.y}, 1.2f, {color.r / 255.f, color.g / 255.f, color.b / 255.f, alpha});
                }
            }
        }
    }

    void GhostView::show(PlayLayer* pl, secret_report::Ghosts const& ghosts, int tick) {
        if (!ghosts || !pl || !pl->m_objectLayer || tick < 0) return hideAll();
        if (ghosts != s_shown) {
            hideAll();
            s_shown = ghosts;
        }
        if (!s_root) {
            s_root = CCNode::create();
            s_root->setID("secret-ways"_spr);
            pl->m_objectLayer->addChild(s_root, 501);
        }
        double const tps = std::max(1.0, Engine::get().playbackMacro().tps);
        for (size_t i = 0; i < ghosts->size(); ++i) {
            auto const& way = (*ghosts)[i];
            int const at = tick - way.fromTick;
            if (at >= 0 && at < static_cast<int>(way.poses.size())) draw(s_ghosts[i], way, i, static_cast<size_t>(at), tps);
            else if (auto const it = s_ghosts.find(i); it != s_ghosts.end()) {
                remove(it->second);
                s_ghosts.erase(it);
            }
        }
    }

    void GhostView::detach() {
        s_root = nullptr;
        s_ghosts.clear();
        s_shown.reset();
    }

}
