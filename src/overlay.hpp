// Declaration of the on-screen overlay.

#pragma once

#include "engine.hpp"
#include "macro.hpp"
#include "../sim/route_path.hpp"

#include <Geode/Geode.hpp>

#include <string>
#include <vector>

namespace ap {

    class Overlay {
    public:
        static void attach(PlayLayer* pl);
        static void detach();

        static void setStatus(std::string const& text);
        static void applySettings();
        // points one segment apart
        static void drawPoints(std::vector<cocos2d::CCPoint> const& points, int fromStep);
        static bool pointsNeedRedraw();
        static void drawRoute(sim::RoutePoints const& points);
        static void clearPath();
        static void setPathVisible(bool visible);

    private:
        static cocos2d::CCDrawNode* s_path;
        static cocos2d::CCLabelBMFont* s_label;
        static int s_pathSegments;
        static sim::RoutePoints s_route;
        static cocos2d::CCRect s_routeArea;
        static cocos2d::CCRect s_pointsArea;
        static std::string s_lastStatus;
        static std::vector<cocos2d::CCPoint> s_lastPoints;
        static int s_lastFrom;
        static cocos2d::CCDrawNode* s_lastNode;
    };

}
