// On-screen overlay: the planned path drawn in the level and the status line.

#include "overlay.hpp"

#include "platform/platform.hpp"
#include "settings.hpp"

#include <algorithm>

using namespace geode::prelude;

namespace ap {

    CCDrawNode* Overlay::s_path = nullptr;
    CCLabelBMFont* Overlay::s_label = nullptr;
    int Overlay::s_pathSegments = 0;
    sim::RoutePoints Overlay::s_route;
    CCRect Overlay::s_routeArea;
    CCRect Overlay::s_pointsArea;
    std::string Overlay::s_lastStatus;
    std::vector<CCPoint> Overlay::s_lastPoints;
    int Overlay::s_lastFrom = -1;
    CCDrawNode* Overlay::s_lastNode = nullptr;

    namespace {
        ccColor4F const kPathColor{0.25f, 0.95f, 0.35f, 0.9f};
        float constexpr kPathRadius = 0.7f;
    }

    // creates the path node and the status label in the level
    void Overlay::attach(PlayLayer* pl) {
        if (!pl) return;

        if (pl->m_objectLayer) {
            s_path = CCDrawNode::create();
            s_path->setID("path"_spr);
            cocos2d::ccBlendFunc blend;
            blend.src = GL_SRC_ALPHA;
            blend.dst = GL_ONE_MINUS_SRC_ALPHA;
            s_path->setBlendFunc(blend);
            pl->m_objectLayer->addChild(s_path, 500);
        }

        s_label = CCLabelBMFont::create("", "chatFont.fnt");
        s_label->setID("status"_spr);
        s_label->setScale(0.55f);
        s_label->setOpacity(220);
        s_label->setZOrder(1000);
        pl->addChild(s_label);
        applySettings();
    }

    // moves the status line to its corner and shows it if enabled
    void Overlay::applySettings() {
        if (!s_label) return;
        auto const& settings = Settings::get();
        auto const winSize = CCDirector::sharedDirector()->getWinSize();
        bool const right = settings.statusCorner == 1 || settings.statusCorner == 3;
        bool const bottom = settings.statusCorner >= 2;
        s_label->setAnchorPoint({right ? 1.f : 0.f, bottom ? 0.f : 1.f});
        s_label->setAlignment(right ? kCCTextAlignmentRight : kCCTextAlignmentLeft);
        float x = right ? winSize.width - (bottom ? 6.f : 44.f) : 6.f;
        float y = bottom ? 4.f : winSize.height - 4.f;
        if constexpr (platform::kTouch) {
            // phones: larger, and clear of camera holes and round corners
            auto const safe = geode::utils::getSafeAreaRect();
            x = right ? std::min(x, safe.getMaxX() - 6.f) : std::max(x, safe.getMinX() + 6.f);
            y = bottom ? std::max(y, safe.getMinY() + 4.f) : std::min(y, safe.getMaxY() - 4.f);
            s_label->setScale(0.65f);
        }
        s_label->setPosition({x, y});
        s_label->setVisible(settings.showStatus && s_label->getString() && *s_label->getString());
    }

    // forgets the nodes, the level deletes them
    void Overlay::detach() {
        s_path = nullptr;
        s_label = nullptr;
        s_pathSegments = 0;
        s_route.reset();
        s_routeArea = CCRect{};
        s_pointsArea = CCRect{};
        s_lastStatus.clear();
        s_lastPoints.clear();
        s_lastFrom = -1;
        s_lastNode = nullptr;
    }

    // changes the status text, skipped if it's the same
    void Overlay::setStatus(std::string const& text) {
        if (!s_label) return;
        if (text == s_lastStatus && s_label->getString() && text == s_label->getString()) return;
        s_lastStatus = text;
        s_label->setString(text.c_str());
        s_label->setVisible(!text.empty() && Settings::get().showStatus);
    }

    // erases the path if something is drawn
    void Overlay::clearPath() {
        if (s_path && s_pathSegments) {
            s_path->clear();
            s_pathSegments = 0;
        }
        s_route.reset();
    }

    namespace {
        void visibleBounds(CCNode* node, CCPoint& low, CCPoint& high) {
            auto const win = CCDirector::sharedDirector()->getWinSize();
            low = node->convertToNodeSpace({0.f, 0.f});
            high = low;
            for (CCPoint const corner : {CCPoint{win.width, 0.f}, CCPoint{0.f, win.height}, CCPoint{win.width, win.height}}) {
                CCPoint const p = node->convertToNodeSpace(corner);
                low = CCPoint(std::min(low.x, p.x), std::min(low.y, p.y));
                high = CCPoint(std::max(high.x, p.x), std::max(high.y, p.y));
            }
        }
    }

    // draws the part of a whole route around the screen, again only for a new route or when the camera leaves that part
    void Overlay::drawRoute(sim::RoutePoints const& points) {
        if (!points) return clearPath();
        if (!s_path) return;
        CCPoint low, high;
        visibleBounds(s_path, low, high);
        if (s_route == points && low.x >= s_routeArea.getMinX() && high.x <= s_routeArea.getMaxX() &&
            low.y >= s_routeArea.getMinY() && high.y <= s_routeArea.getMaxY()) return;
        float const marginX = high.x - low.x;
        float const marginY = high.y - low.y;
        s_route = points;
        s_routeArea = CCRect(low.x - marginX, low.y - marginY, 3.f * marginX, 3.f * marginY);
        s_path->clear();
        s_path->setVisible(true);
        s_pathSegments = 0;
        auto const inside = [](sim::RoutePoint const& p) {
            return p.x >= s_routeArea.getMinX() && p.x <= s_routeArea.getMaxX() && p.y >= s_routeArea.getMinY() && p.y <= s_routeArea.getMaxY();
        };
        for (size_t i = 0; i + 1 < points->size(); ++i) {
            auto const& a = (*points)[i];
            auto const& b = (*points)[i + 1];
            if (!inside(a) && !inside(b)) continue;
            s_path->drawSegment({a.x, a.y}, {b.x, b.y}, kPathRadius, kPathColor);
            ++s_pathSegments;
        }
    }

    // shows or hides the path
    // could be used for a setting that hides the drawn path, keep
    void Overlay::setPathVisible(bool visible) {
        if (s_path) s_path->setVisible(visible);
    }

    bool Overlay::pointsNeedRedraw() {
        if (!s_path || s_route || s_lastNode != s_path || s_pathSegments == 0) return false;
        CCPoint low, high;
        visibleBounds(s_path, low, high);
        return low.x < s_pointsArea.getMinX() || high.x > s_pointsArea.getMaxX() ||
               low.y < s_pointsArea.getMinY() || high.y > s_pointsArea.getMaxY();
    }

    // draws the part of the live path around the screen, redraws only if the points changed or the camera left that part
    void Overlay::drawPoints(std::vector<cocos2d::CCPoint> const& points, int fromStep) {
        if (!s_path) return;
        CCPoint low, high;
        visibleBounds(s_path, low, high);
        bool const inArea = low.x >= s_pointsArea.getMinX() && high.x <= s_pointsArea.getMaxX() &&
                            low.y >= s_pointsArea.getMinY() && high.y <= s_pointsArea.getMaxY();
        bool const same = !s_route && inArea && s_lastNode == s_path && s_lastFrom == fromStep && s_pathSegments > 0 &&
                          s_lastPoints.size() == points.size() &&
                          std::equal(points.begin(), points.end(), s_lastPoints.begin(),
                                     [](cocos2d::CCPoint const& a, cocos2d::CCPoint const& b) {
                                         return a.x == b.x && a.y == b.y;
                                     });
        if (same) {
            s_path->setVisible(true);
            return;
        }
        float const width = high.x - low.x;
        float const height = high.y - low.y;
        float const marginX = 1.5f * width;
        float const marginY = 1.5f * height;
        s_pointsArea = CCRect(low.x - marginX, low.y - marginY, width + 2.f * marginX, height + 2.f * marginY);
        s_route.reset();
        s_lastPoints = points;
        s_lastFrom = fromStep;
        s_lastNode = s_path;
        s_path->clear();
        s_path->setVisible(true);
        s_pathSegments = 0;
        if (points.size() < 2) return;
        auto const inside = [](CCPoint const& p) {
            return p.x >= s_pointsArea.getMinX() && p.x <= s_pointsArea.getMaxX() &&
                   p.y >= s_pointsArea.getMinY() && p.y <= s_pointsArea.getMaxY();
        };
        for (size_t i = 0; i + 1 < points.size(); ++i) {
            if (!inside(points[i]) && !inside(points[i + 1])) continue;
            s_path->drawSegment(points[i], points[i + 1], kPathRadius, kPathColor);
            ++s_pathSegments;
        }
    }

}
