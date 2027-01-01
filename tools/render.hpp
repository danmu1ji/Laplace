// Hitbox renderer for apsim CLI: exports whole-level panoramic PNG images and side-scrolling videos (via ffmpeg).
// Uses the exact simulator geometry (circles/saws, rotated OBBs, slopes, moving/toggled objects, 3 player hitboxes).

#pragma once

#include "../sim/gd.hpp"
#include "../sim/object_ids.hpp"
#include "../sim/world.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ap::render {

    // the random seed a bot sets while a macro plays: on every tick, or once after the level resets
    struct MacroSeed {
        enum Mode { None, EveryTick, OnReset };
        Mode mode = None;
        uint32_t value = 0;

        void afterReset(sim::Game& g) const {
            if (mode != None) g.rng = value;
        }
        void beforeTick(sim::Game& g) const {
            if (mode == EveryTick) g.rng = value;
        }
    };

    struct RenderOptions {
        std::string imagePath;
        std::string videoPath;
        double fromPct = -1.0;       // 0..100 when >= 0
        double toPct = -1.0;
        int fromTick = -1;
        int toTick = -1;
        int width = 0;               // 0 = auto
        int height = 0;              // 0 = auto
        int resolution = 720;        // video 16:9 gameplay height (720, 1080, 1440, 2160, 4320, ...)
        double pxPerBlock = 0.0;     // image: pixels per 30-unit GD block (0 = auto, e.g. 30.0 -> 1.0 px/coord)
        double pxPerCoord = 0.0;     // image: pixels per single GD coordinate unit (overrides pxPerBlock if > 0)
        bool splitImage = false;     // image: split into equal-resolution in-game 16:9 camera tiles (16:10 with HUD)
        int ghostFreq = 80;          // image: draw player 3-hitbox ghost once per N ticks (min 1, default 80)
        bool hitboxTrail = false;    // video: keep stamped player 3-hitboxes drawn behind the player (default off)
        int hitboxTrailFreq = 1;     // video: stamp hitbox trail once per N ticks when enabled (min 1, default 1)
        double hitboxTrailInterval = 0.0;  // video/preview: when > 0, stamp hitbox trail every S seconds of sim time (TPS-independent, e.g. 0.05)
        double playerHitboxThickness = 3.0;  // player 3-hitbox stroke thickness in pixels (default 3px)
        int fps = 60;
        double speed = 1.0;          // video playback speed multiplier
        double zoom = 1.0;           // zoom multiplier (1.0 = default)
        bool showHitboxes = true;
        bool showObjects = true;
        bool showTrail = true;
        bool showInputs = true;      // click / release / swift markers on path & HUD
        bool showHud = true;         // when true, canvas stretches vertically (16:10 for video; top+bottom bands for image) so no UI covers gameplay
        bool showModeBounds = true;
        bool showMovingGhosts = true;
        MacroSeed seed;              // the caller has done afterReset on the start state
    };

    struct Color {
        uint8_t r = 255, g = 255, b = 255, a = 255;
    };

    namespace detail {

        // 5x7 crisp bitmap font for ASCII 32..95 (lowercase mapped to uppercase)
        inline const uint8_t* glyph5x7(char ch) {
            if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
            static constexpr uint8_t kBlank[7] = {0, 0, 0, 0, 0, 0, 0};
            static constexpr uint8_t kFont[][7] = {
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  // ' '
                {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},  // '!'
                {0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00},  // '"'
                {0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00},  // '#'
                {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04},  // '$'
                {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},  // '%'
                {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D},  // '&'
                {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},  // '''
                {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02},  // '('
                {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},  // ')'
                {0x00, 0x0A, 0x04, 0x1F, 0x04, 0x0A, 0x00},  // '*'
                {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},  // '+'
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08},  // ','
                {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},  // '-'
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},  // '.'
                {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10},  // '/'
                {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // '0'
                {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // '1'
                {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},  // '2'
                {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},  // '3'
                {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // '4'
                {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // '5'
                {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // '6'
                {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // '7'
                {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // '8'
                {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // '9'
                {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},  // ':'
                {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x04, 0x08},  // ';'
                {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02},  // '<'
                {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},  // '='
                {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},  // '>'
                {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},  // '?'
                {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E},  // '@'
                {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},  // 'A'
                {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},  // 'B'
                {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},  // 'C'
                {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},  // 'D'
                {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},  // 'E'
                {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},  // 'F'
                {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},  // 'G'
                {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},  // 'H'
                {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 'I'
                {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},  // 'J'
                {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},  // 'K'
                {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},  // 'L'
                {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},  // 'M'
                {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},  // 'N'
                {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},  // 'O'
                {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},  // 'P'
                {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},  // 'Q'
                {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},  // 'R'
                {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},  // 'S'
                {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},  // 'T'
                {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},  // 'U'
                {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},  // 'V'
                {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11},  // 'W'
                {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},  // 'X'
                {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},  // 'Y'
                {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},  // 'Z'
                {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},  // '['
                {0x10, 0x08, 0x08, 0x04, 0x02, 0x02, 0x01},  // '\'
                {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},  // ']'
                {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00},  // '^'
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},  // '_'
            };
            if (ch == '~') {
                static constexpr uint8_t kTilde[7] = {0x00, 0x00, 0x0C, 0x13, 0x00, 0x00, 0x00};
                return kTilde;
            }
            if (ch == '|') {
                static constexpr uint8_t kPipe[7] = {0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04};
                return kPipe;
            }
            if (ch < 32 || ch > 95) return kBlank;
            return kFont[ch - 32];
        }

        // Software RGB24 canvas with Y-clipping and alpha-blended anti-aliased primitives
        struct Canvas {
            int w = 0;
            int h = 0;
            int clipY0 = 0;
            int clipY1 = 0;
            std::vector<uint8_t> rgb;

            Canvas() = default;
            Canvas(int width, int height)
                    : w(width), h(height), clipY0(0), clipY1(height - 1),
                      rgb(static_cast<size_t>(width) * height * 3, 0) {}

            void setClipY(int y0, int y1) {
                clipY0 = std::clamp(y0, 0, h - 1);
                clipY1 = std::clamp(y1, clipY0, h - 1);
            }
            void resetClip() {
                clipY0 = 0;
                clipY1 = h - 1;
            }

            void clear(Color c) {
                for (size_t i = 0; i < rgb.size(); i += 3) {
                    rgb[i] = c.r;
                    rgb[i + 1] = c.g;
                    rgb[i + 2] = c.b;
                }
            }

            void copyToRgba(uint8_t* dst) const {
                size_t const nPix = static_cast<size_t>(w) * static_cast<size_t>(h);
                uint8_t const* src = rgb.data();
                for (size_t i = 0; i < nPix; ++i, src += 3, dst += 4) {
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                    dst[3] = 255;
                }
            }

            inline void blend(int x, int y, Color c, float cov = 1.f) {
                if (x < 0 || x >= w || y < clipY0 || y > clipY1) return;
                float const alpha = (c.a / 255.f) * cov;
                if (alpha <= 0.001f) return;
                size_t const idx = (static_cast<size_t>(y) * w + x) * 3;
                if (alpha >= 0.999f) {
                    rgb[idx] = c.r;
                    rgb[idx + 1] = c.g;
                    rgb[idx + 2] = c.b;
                } else {
                    float const inv = 1.f - alpha;
                    rgb[idx] = static_cast<uint8_t>(c.r * alpha + rgb[idx] * inv + 0.5f);
                    rgb[idx + 1] = static_cast<uint8_t>(c.g * alpha + rgb[idx + 1] * inv + 0.5f);
                    rgb[idx + 2] = static_cast<uint8_t>(c.b * alpha + rgb[idx + 2] * inv + 0.5f);
                }
            }

            void fillRect(int x0, int y0, int x1, int y1, Color c) {
                if (x0 > x1) std::swap(x0, x1);
                if (y0 > y1) std::swap(y0, y1);
                x0 = std::max(0, x0);
                y0 = std::max(clipY0, y0);
                x1 = std::min(w - 1, x1);
                y1 = std::min(clipY1, y1);
                if (x0 > x1 || y0 > y1) return;
                if (c.a == 255) {
                    for (int y = y0; y <= y1; ++y) {
                        uint8_t* p = rgb.data() + (static_cast<size_t>(y) * w + x0) * 3;
                        for (int x = x0; x <= x1; ++x, p += 3) {
                            p[0] = c.r;
                            p[1] = c.g;
                            p[2] = c.b;
                        }
                    }
                    return;
                }
                float const a = c.a / 255.f;
                float const inv = 1.f - a;
                for (int y = y0; y <= y1; ++y) {
                    uint8_t* p = rgb.data() + (static_cast<size_t>(y) * w + x0) * 3;
                    for (int x = x0; x <= x1; ++x, p += 3) {
                        p[0] = static_cast<uint8_t>(c.r * a + p[0] * inv + 0.5f);
                        p[1] = static_cast<uint8_t>(c.g * a + p[1] * inv + 0.5f);
                        p[2] = static_cast<uint8_t>(c.b * a + p[2] * inv + 0.5f);
                    }
                }
            }

            void strokeRect(int x0, int y0, int x1, int y1, Color c, int thick = 1) {
                if (x0 > x1) std::swap(x0, x1);
                if (y0 > y1) std::swap(y0, y1);
                int const t = std::max(1, thick);
                if (x1 - x0 + 1 <= 2 * t || y1 - y0 + 1 <= 2 * t) {
                    fillRect(x0, y0, x1, y1, c);
                    return;
                }
                fillRect(x0, y0, x1, y0 + t - 1, c);
                fillRect(x0, y1 - t + 1, x1, y1, c);
                fillRect(x0, y0 + t, x0 + t - 1, y1 - t, c);
                fillRect(x1 - t + 1, y0 + t, x1, y1 - t, c);
            }

            // Fast 1px Bresenham line for dense hitbox trails (hundreds of stamped hitboxes per frame)
            void drawLineFast(int x0, int y0, int x1, int y1, Color c) {
                if ((x0 < 0 && x1 < 0) || (x0 >= w && x1 >= w) || (y0 < clipY0 && y1 < clipY0) || (y0 > clipY1 && y1 > clipY1))
                    return;
                int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
                int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
                int err = dx + dy;
                while (true) {
                    blend(x0, y0, c);
                    if (x0 == x1 && y0 == y1) break;
                    int const e2 = 2 * err;
                    if (e2 >= dy) { err += dy; x0 += sx; }
                    if (e2 <= dx) { err += dx; y0 += sy; }
                }
            }

            void drawLine(float x0, float y0, float x1, float y1, Color c, float thick = 1.5f) {
                float const dx = x1 - x0;
                float const dy = y1 - y0;
                float const len2 = dx * dx + dy * dy;
                float const half = thick * 0.5f;
                int const bx0 = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - half - 1.5f)));
                int const bx1 = std::min(w - 1, static_cast<int>(std::ceil(std::max(x0, x1) + half + 1.5f)));
                int const by0 = std::max(clipY0, static_cast<int>(std::floor(std::min(y0, y1) - half - 1.5f)));
                int const by1 = std::min(clipY1, static_cast<int>(std::ceil(std::max(y0, y1) + half + 1.5f)));
                if (bx0 > bx1 || by0 > by1) return;
                if (len2 < 1e-4f) {
                    fillCircle(x0, y0, half, c);
                    return;
                }
                float const invLen2 = 1.f / len2;
                for (int y = by0; y <= by1; ++y) {
                    float const py = y + 0.5f;
                    for (int x = bx0; x <= bx1; ++x) {
                        float const px = x + 0.5f;
                        float const t = std::clamp(((px - x0) * dx + (py - y0) * dy) * invLen2, 0.f, 1.f);
                        float const cx = x0 + t * dx;
                        float const cy = y0 + t * dy;
                        float const d = std::hypot(px - cx, py - cy);
                        if (d < half + 0.85f) {
                            float const cov = std::clamp((half + 0.5f - d), 0.f, 1.f);
                            blend(x, y, c, cov);
                        }
                    }
                }
            }

            void drawDashedLine(float x0, float y0, float x1, float y1, Color c, float thick = 1.f, float dash = 6.f, float gap = 5.f) {
                float const dx = x1 - x0;
                float const dy = y1 - y0;
                float const len = std::hypot(dx, dy);
                if (len < 1e-3f) return;
                float const ux = dx / len;
                float const uy = dy / len;
                for (float s = 0.f; s < len; s += dash + gap) {
                    float const e = std::min(len, s + dash);
                    drawLine(x0 + ux * s, y0 + uy * s, x0 + ux * e, y0 + uy * e, c, thick);
                }
            }

            void fillCircle(float cx, float cy, float r, Color c) {
                if (r <= 0.f) return;
                int const x0 = std::max(0, static_cast<int>(std::floor(cx - r - 1.5f)));
                int const x1 = std::min(w - 1, static_cast<int>(std::ceil(cx + r + 1.5f)));
                int const y0 = std::max(clipY0, static_cast<int>(std::floor(cy - r - 1.5f)));
                int const y1 = std::min(clipY1, static_cast<int>(std::ceil(cy + r + 1.5f)));
                for (int y = y0; y <= y1; ++y) {
                    float const dy = (y + 0.5f) - cy;
                    for (int x = x0; x <= x1; ++x) {
                        float const dx = (x + 0.5f) - cx;
                        float const d = std::hypot(dx, dy);
                        if (d < r + 0.85f) {
                            float const cov = std::clamp(r + 0.5f - d, 0.f, 1.f);
                            blend(x, y, c, cov);
                        }
                    }
                }
            }

            void strokeCircle(float cx, float cy, float r, Color c, float thick = 1.6f) {
                if (r <= 0.f) return;
                float const half = thick * 0.5f;
                int const x0 = std::max(0, static_cast<int>(std::floor(cx - r - half - 1.5f)));
                int const x1 = std::min(w - 1, static_cast<int>(std::ceil(cx + r + half + 1.5f)));
                int const y0 = std::max(clipY0, static_cast<int>(std::floor(cy - r - half - 1.5f)));
                int const y1 = std::min(clipY1, static_cast<int>(std::ceil(cy + r + half + 1.5f)));
                for (int y = y0; y <= y1; ++y) {
                    float const dy = (y + 0.5f) - cy;
                    for (int x = x0; x <= x1; ++x) {
                        float const dx = (x + 0.5f) - cx;
                        float const d = std::fabs(std::hypot(dx, dy) - r);
                        if (d < half + 0.85f) {
                            float const cov = std::clamp(half + 0.5f - d, 0.f, 1.f);
                            blend(x, y, c, cov);
                        }
                    }
                }
            }

            void fillPoly(std::pair<float, float> const* pts, int n, Color c) {
                if (n < 3) return;
                float minY = pts[0].second, maxY = pts[0].second;
                for (int i = 1; i < n; ++i) {
                    minY = std::min(minY, pts[i].second);
                    maxY = std::max(maxY, pts[i].second);
                }
                int const y0 = std::max(clipY0, static_cast<int>(std::floor(minY)));
                int const y1 = std::min(clipY1, static_cast<int>(std::ceil(maxY)));
                float xs[16];
                for (int y = y0; y <= y1; ++y) {
                    float const sy = y + 0.5f;
                    int cnt = 0;
                    for (int i = 0, j = n - 1; i < n; j = i++) {
                        float const yi = pts[i].second, yj = pts[j].second;
                        if ((yi <= sy && yj > sy) || (yj <= sy && yi > sy)) {
                            float const t = (sy - yi) / (yj - yi);
                            if (cnt < 16) xs[cnt++] = pts[i].first + t * (pts[j].first - pts[i].first);
                        }
                    }
                    std::sort(xs, xs + cnt);
                    for (int k = 0; k + 1 < cnt; k += 2) {
                        int const ix0 = std::max(0, static_cast<int>(std::floor(xs[k])));
                        int const ix1 = std::min(w - 1, static_cast<int>(std::ceil(xs[k + 1]) - 1));
                        for (int x = ix0; x <= ix1; ++x) blend(x, y, c);
                    }
                }
            }

            void strokePoly(std::pair<float, float> const* pts, int n, Color c, float thick = 1.5f) {
                for (int i = 0; i < n; ++i) {
                    auto const& a = pts[i];
                    auto const& b = pts[(i + 1) % n];
                    drawLine(a.first, a.second, b.first, b.second, c, thick);
                }
            }

            void strokePolyFast(std::pair<float, float> const* pts, int n, Color c) {
                for (int i = 0; i < n; ++i) {
                    auto const& a = pts[i];
                    auto const& b = pts[(i + 1) % n];
                    drawLineFast(static_cast<int>(std::lround(a.first)), static_cast<int>(std::lround(a.second)),
                                 static_cast<int>(std::lround(b.first)), static_cast<int>(std::lround(b.second)), c);
                }
            }

            int measureText(std::string_view text, int scale = 1) const {
                if (text.empty()) return 0;
                return static_cast<int>(text.size()) * (6 * scale) - scale;
            }

            void drawText(int x, int y, std::string_view text, Color c, int scale = 1, bool shadow = true) {
                int cx = x;
                for (char ch : text) {
                    uint8_t const* g = glyph5x7(ch);
                    for (int r = 0; r < 7; ++r) {
                        uint8_t const bits = g[r];
                        for (int col = 0; col < 5; ++col) {
                            if (!((bits >> (4 - col)) & 1u)) continue;
                            int const px = cx + col * scale;
                            int const py = y + r * scale;
                            if (shadow) fillRect(px + scale, py + scale, px + 2 * scale - 1, py + 2 * scale - 1, {0, 0, 0, 175});
                            fillRect(px, py, px + scale - 1, py + scale - 1, c);
                        }
                    }
                    cx += 6 * scale;
                }
            }
        };

        // Pure-C++ compressed PNG writer (PNG Sub filter + fixed-Huffman LZ77 DEFLATE, zero external libs).
        inline bool writePng(std::string const& path, Canvas const& cv) {
            auto crc32 = [](uint8_t const* data, size_t len, uint32_t init = 0) {
                static uint32_t tab[256];
                static bool built = false;
                if (!built) {
                    for (uint32_t i = 0; i < 256; ++i) {
                        uint32_t c = i;
                        for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                        tab[i] = c;
                    }
                    built = true;
                }
                uint32_t c = ~init;
                for (size_t i = 0; i < len; ++i) c = tab[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
                return ~c;
            };
            auto putBE32 = [](std::vector<uint8_t>& out, uint32_t v) {
                out.push_back(static_cast<uint8_t>(v >> 24));
                out.push_back(static_cast<uint8_t>(v >> 16));
                out.push_back(static_cast<uint8_t>(v >> 8));
                out.push_back(static_cast<uint8_t>(v));
            };
            auto addChunk = [&](std::vector<uint8_t>& out, char const type[4], std::vector<uint8_t> const& data) {
                putBE32(out, static_cast<uint32_t>(data.size()));
                size_t const start = out.size();
                out.insert(out.end(), type, type + 4);
                out.insert(out.end(), data.begin(), data.end());
                uint32_t const c = crc32(out.data() + start, 4 + data.size());
                putBE32(out, c);
            };

            size_t const rowBytes = static_cast<size_t>(cv.w) * 3;
            std::vector<uint8_t> raw;
            raw.reserve(static_cast<size_t>(cv.h) * (rowBytes + 1));
            for (int y = 0; y < cv.h; ++y) {
                raw.push_back(1);  // Sub filter
                uint8_t const* row = cv.rgb.data() + static_cast<size_t>(y) * rowBytes;
                for (size_t i = 0; i < rowBytes; ++i) {
                    uint8_t const left = i >= 3 ? row[i - 3] : 0;
                    raw.push_back(static_cast<uint8_t>(row[i] - left));
                }
            }

            uint32_t s1 = 1, s2 = 0;
            for (uint8_t b : raw) {
                s1 += b;
                if (s1 >= 65521u) s1 -= 65521u;
                s2 += s1;
                if (s2 >= 65521u) s2 -= 65521u;
            }
            uint32_t const adler = (s2 << 16) | s1;

            std::vector<uint8_t> zdata;
            zdata.reserve(raw.size() / 4 + 64);
            zdata.push_back(0x78);
            zdata.push_back(0x01);
            uint32_t bitBuf = 0;
            int bitCnt = 0;
            auto putBits = [&](uint32_t val, int n) {
                bitBuf |= (val << bitCnt);
                bitCnt += n;
                while (bitCnt >= 8) {
                    zdata.push_back(static_cast<uint8_t>(bitBuf & 0xFFu));
                    bitBuf >>= 8;
                    bitCnt -= 8;
                }
            };
            auto putRevBits = [&](uint32_t code, int n) {
                uint32_t r = 0;
                for (int i = 0; i < n; ++i) r = (r << 1) | ((code >> i) & 1u);
                putBits(r, n);
            };
            auto emitLitLen = [&](int sym) {
                if (sym <= 143) putRevBits(0x30u + sym, 8);
                else if (sym <= 255) putRevBits(0x190u + (sym - 144), 9);
                else if (sym <= 279) putRevBits(static_cast<uint32_t>(sym - 256), 7);
                else putRevBits(0xC0u + (sym - 280), 8);
            };

            static constexpr int kLenBase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                                 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
            static constexpr int kLenExt[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
            static constexpr int kDistBase[30] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                                  33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                                  1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
            static constexpr int kDistExt[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                                 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

            putBits(1, 1);
            putBits(1, 2);

            constexpr size_t kHashSize = 1u << 15;
            std::vector<int> head(kHashSize, -1);
            auto hash3 = [&](size_t pos) {
                uint32_t const v = (static_cast<uint32_t>(raw[pos]) << 16) |
                                   (static_cast<uint32_t>(raw[pos + 1]) << 8) | raw[pos + 2];
                return ((v * 2654435761u) >> 17) & (kHashSize - 1);
            };

            size_t const n = raw.size();
            for (size_t i = 0; i < n;) {
                int bestLen = 0;
                int bestDist = 0;
                if (i + 3 <= n) {
                    uint32_t const h = hash3(i);
                    int const prev = head[h];
                    head[h] = static_cast<int>(i);
                    if (prev >= 0) {
                        size_t const dist = i - static_cast<size_t>(prev);
                        if (dist > 0 && dist <= 32768) {
                            size_t const maxL = std::min<size_t>(258, n - i);
                            size_t l = 0;
                            while (l < maxL && raw[static_cast<size_t>(prev) + l] == raw[i + l]) ++l;
                            if (l >= 3) {
                                bestLen = static_cast<int>(l);
                                bestDist = static_cast<int>(dist);
                            }
                        }
                    }
                    if (bestLen < 258 && i >= 1 && raw[i] == raw[i - 1]) {
                        size_t const maxL = std::min<size_t>(258, n - i);
                        size_t l = 0;
                        while (l < maxL && raw[i + l] == raw[i - 1]) ++l;
                        if (static_cast<int>(l) > bestLen && l >= 3) {
                            bestLen = static_cast<int>(l);
                            bestDist = 1;
                        }
                    }
                }
                if (bestLen >= 3) {
                    int lc = 28;
                    for (int k = 0; k < 28; ++k)
                        if (bestLen < kLenBase[k + 1]) { lc = k; break; }
                    emitLitLen(257 + lc);
                    if (kLenExt[lc]) putBits(static_cast<uint32_t>(bestLen - kLenBase[lc]), kLenExt[lc]);
                    int dc = 29;
                    for (int k = 0; k < 29; ++k)
                        if (bestDist < kDistBase[k + 1]) { dc = k; break; }
                    putRevBits(static_cast<uint32_t>(dc), 5);
                    if (kDistExt[dc]) putBits(static_cast<uint32_t>(bestDist - kDistBase[dc]), kDistExt[dc]);
                    size_t const stepEnd = std::min(n > 2 ? n - 2 : 0, i + static_cast<size_t>(bestLen));
                    for (size_t j = i + 1; j < stepEnd && j < i + 8; ++j) head[hash3(j)] = static_cast<int>(j);
                    i += static_cast<size_t>(bestLen);
                } else {
                    emitLitLen(raw[i]);
                    ++i;
                }
            }
            emitLitLen(256);
            if (bitCnt > 0) zdata.push_back(static_cast<uint8_t>(bitBuf & 0xFFu));
            putBE32(zdata, adler);

            std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            std::vector<uint8_t> ihdr;
            putBE32(ihdr, static_cast<uint32_t>(cv.w));
            putBE32(ihdr, static_cast<uint32_t>(cv.h));
            ihdr.push_back(8);
            ihdr.push_back(2);
            ihdr.push_back(0);
            ihdr.push_back(0);
            ihdr.push_back(0);
            addChunk(png, "IHDR", ihdr);
            addChunk(png, "IDAT", zdata);
            addChunk(png, "IEND", {});

            std::ofstream out(path, std::ios::binary);
            if (!out) return false;
            out.write(reinterpret_cast<char const*>(png.data()), static_cast<std::streamsize>(png.size()));
            return static_cast<bool>(out);
        }

        // Player OBB matching collision2.cpp::playerObb
        inline sim::OBB makePlayerObb(sim::Player const& p) {
            sim::OBB box;
            float const sw = p.obbDirty ? p.spriteWidthScale : p.obbScaleW;
            float const sh = p.obbDirty ? p.spriteHeightScale : p.obbScaleH;
            box.calculateWithCenter(sim::Point{p.x, p.y}, sw * p.width * p.scaleX, sh * p.height * p.scaleY,
                                    -p.rotation * 0.017453292f);
            return box;
        }

        struct HitboxStamp {
            int tick = 0;
            float x = 0.f;
            sim::Rect outer{};
            sim::Rect inner{};
            sim::OBB obb{};
        };

        inline HitboxStamp makeStamp(int tick, sim::Player const& p) {
            return HitboxStamp{tick, p.x, sim::playerRect(p), sim::playerInnerRect(p), makePlayerObb(p)};
        }

        struct ModeInfo {
            char const* name;
            char const* shortName;
            Color color;
        };

        inline ModeInfo modeInfoOf(sim::Player const& p) {
            if (p.isDart) return {"WAVE", "WAV", {34, 211, 238, 255}};
            if (p.isShip) return {"SHIP", "SHP", {244, 114, 182, 255}};
            if (p.isBall) return {"BALL", "BAL", {251, 113, 133, 255}};
            if (p.isBird) return {"UFO", "UFO", {251, 146, 60, 255}};
            if (p.isRobot) return {"ROBOT", "ROB", {226, 232, 240, 255}};
            if (p.isSpider) return {"SPIDER", "SPD", {192, 132, 252, 255}};
            if (p.isSwing) return {"SWING", "SWG", {250, 204, 21, 255}};
            return {"CUBE", "CUB", {74, 222, 128, 255}};
        }

        inline uint16_t modeStateKey(sim::Player const& p, bool dual) {
            uint16_t k = 0;
            if (p.isShip) k = 1;
            else if (p.isBall) k = 2;
            else if (p.isBird) k = 3;
            else if (p.isDart) k = 4;
            else if (p.isRobot) k = 5;
            else if (p.isSpider) k = 6;
            else if (p.isSwing) k = 7;
            if (p.vehicleSize < 1.f) k |= 16;
            if (p.isUpsideDown) k |= 32;
            if (dual) k |= 64;
            return k;
        }

        struct ObjSnap {
            int idx = -1;
            int type = sim::Decoration;
            int id = 0;
            sim::Rect rect{};
            sim::Point center{};
            float radius = 0.f;
            float rot = 0.f;
            int slopeDir = 0;
            bool slopeHazard = false;
            bool passable = false;
            bool hasObb = false;
            sim::OBB obb{};
            bool disabled = false;
            bool moved = false;
            sim::Rect startRect{};
            sim::Point startCenter{};
        };

        inline ObjSnap snapshotObj(sim::Game& g, int idx) {
            sim::GObj go = g.obj(idx);
            sim::Obj const& o = *go.o;
            ObjSnap s;
            s.idx = idx;
            s.type = o.type;
            s.id = o.id;
            s.disabled = go.disabled();
            if (s.disabled) return s;
            s.rect = go.getObjectRect();
            s.center = go.getRealPosition();
            s.radius = o.radius > 0.f ? go.circleRadius() : 0.f;
            s.rot = go.rotation();
            s.slopeDir = go.slopeDir();
            s.slopeHazard = o.slopeHazard != 0;
            s.passable = o.passable != 0;
            s.hasObb = go.hasOrientedBox() && !(s.radius > 0.f);
            if (s.hasObb) s.obb = sim::objectObb(go);
            s.startRect = o.rect;
            s.startCenter = {static_cast<float>(o.posX), static_cast<float>(o.posY)};
            s.moved = std::hypot(s.center.x - s.startCenter.x, s.center.y - s.startCenter.y) > 4.f;
            return s;
        }

        struct View {
            float x0 = 0.f;
            float y1 = 0.f;  // world Y at top of gameplay area (y = viewY0 pixel)
            float scale = 1.f;
            int viewY0 = 0;  // top pixel of gameplay area (below top HUD bar)
            int viewH = 0;   // gameplay area pixel height
            int w = 0;
            int h = 0;

            inline float sx(float wx) const { return (wx - x0) * scale; }
            inline float sy(float wy) const { return static_cast<float>(viewY0) + (y1 - wy) * scale; }
            inline bool visibleRect(sim::Rect const& r, float margin = 60.f) const {
                float const rx0 = sx(r.x), rx1 = sx(r.x + r.w);
                float const ry0 = sy(r.y + r.h), ry1 = sy(r.y);
                return rx1 >= -margin && rx0 <= w + margin && ry1 >= viewY0 - margin && ry0 <= viewY0 + viewH + margin;
            }
        };

        inline void portalStyle(int type, int id, Color& col, char const*& tag) {
            using namespace sim;
            col = {80, 185, 255, 255};
            tag = "PRT";
            switch (type) {
                case CubePortal: col = {74, 222, 128, 255}; tag = "CUB"; break;
                case ShipPortal: col = {244, 114, 182, 255}; tag = "SHP"; break;
                case BallPortal: col = {251, 113, 133, 255}; tag = "BAL"; break;
                case UfoPortal: col = {251, 146, 60, 255}; tag = "UFO"; break;
                case WavePortal: col = {34, 211, 238, 255}; tag = "WAV"; break;
                case RobotPortal: col = {226, 232, 240, 255}; tag = "ROB"; break;
                case SpiderPortal: col = {192, 132, 252, 255}; tag = "SPD"; break;
                case SwingPortal: col = {250, 204, 21, 255}; tag = "SWG"; break;
                case NormalGravityPortal: col = {56, 189, 248, 255}; tag = "G-"; break;
                case InverseGravityPortal: col = {253, 224, 71, 255}; tag = "G+"; break;
                case GravityTogglePortal: col = {74, 222, 128, 255}; tag = "G~"; break;
                case MiniSizePortal: col = {232, 121, 249, 255}; tag = "MIN"; break;
                case RegularSizePortal: col = {134, 239, 172, 255}; tag = "BIG"; break;
                case DualPortal: col = {251, 146, 60, 255}; tag = "2P"; break;
                case SoloPortal: col = {96, 165, 250, 255}; tag = "1P"; break;
                case InverseMirrorPortal: col = {245, 158, 11, 255}; tag = "MIR"; break;
                case NormalMirrorPortal: col = {59, 130, 246, 255}; tag = "UNM"; break;
                case TeleportPortal: col = {45, 212, 191, 255}; tag = "TP"; break;
                case Modifier:
                    if (id == ObjId::SpeedSlow) { col = {245, 158, 11, 255}; tag = "0.5X"; }
                    else if (id == ObjId::SpeedNormal) { col = {56, 189, 248, 255}; tag = "1X"; }
                    else if (id == ObjId::SpeedFast) { col = {74, 222, 128, 255}; tag = "2X"; }
                    else if (id == ObjId::SpeedFaster) { col = {232, 121, 249, 255}; tag = "3X"; }
                    else if (id == ObjId::SpeedFastest) { col = {251, 113, 133, 255}; tag = "4X"; }
                    break;
                default: break;
            }
        }

        inline void orbStyle(int type, Color& col, char& sym) {
            using namespace sim;
            col = {255, 224, 51, 255};
            sym = 'O';
            switch (type) {
                case YellowJumpRing: col = {255, 224, 51, 255}; sym = 'Y'; break;
                case PinkJumpRing: col = {255, 102, 204, 255}; sym = 'P'; break;
                case RedJumpRing: col = {255, 64, 51, 255}; sym = 'R'; break;
                case GravityRing: col = {56, 182, 255, 255}; sym = 'G'; break;
                case GreenRing: col = {50, 232, 85, 255}; sym = 'E'; break;
                case DropRing: col = {235, 240, 250, 255}; sym = 'B'; break;
                case DashRing: col = {50, 232, 85, 255}; sym = '>'; break;
                case GravityDashRing: col = {232, 85, 255, 255}; sym = '>'; break;
                case SpiderOrb: col = {184, 85, 255, 255}; sym = '|'; break;
                case TeleportOrb: col = {45, 212, 191, 255}; sym = 'T'; break;
                case CustomRing: col = {253, 230, 138, 255}; sym = '*'; break;
                default: break;
            }
        }

        inline Color padColor(int type) {
            using namespace sim;
            switch (type) {
                case YellowJumpPad: return {255, 224, 51, 255};
                case PinkJumpPad: return {255, 102, 204, 255};
                case RedJumpPad: return {255, 64, 51, 255};
                case GravityPad: return {56, 182, 255, 255};
                case SpiderPad: return {184, 85, 255, 255};
                default: return {255, 224, 51, 255};
            }
        }

        inline bool isRenderableObject(sim::Obj const& o) {
            if (o.type == sim::Decoration || o.type == sim::EnterEffectObject) return false;
            if (o.type == sim::Modifier) return o.isSpeedPortal();
            if (o.type == sim::CollisionObject || o.type == sim::Special) return false;
            return true;
        }

        inline void drawObjSnap(Canvas& cv, View const& v, ObjSnap const& s, bool showGhost, float lineMul = 1.f) {
            if (s.disabled) return;
            using namespace sim;
            if (s.radius <= 0.f && !v.visibleRect(s.rect)) return;
            if (s.radius > 0.f) {
                sim::Rect const cr{s.center.x - s.radius, s.center.y - s.radius, s.radius * 2.f, s.radius * 2.f};
                if (!v.visibleRect(cr)) return;
            }

            if (showGhost && s.moved) {
                float const x0 = v.sx(s.startCenter.x), y0 = v.sy(s.startCenter.y);
                float const x1 = v.sx(s.center.x), y1 = v.sy(s.center.y);
                cv.drawDashedLine(x0, y0, x1, y1, {160, 175, 210, 90}, 1.f * lineMul, 4.f * lineMul, 4.f * lineMul);
                if (s.radius > 0.f) {
                    cv.strokeCircle(x0, y0, s.radius * v.scale, {180, 90, 95, 65}, 1.f * lineMul);
                } else {
                    cv.strokeRect(static_cast<int>(std::lround(v.sx(s.startRect.x))),
                                  static_cast<int>(std::lround(v.sy(s.startRect.y + s.startRect.h))),
                                  static_cast<int>(std::lround(v.sx(s.startRect.x + s.startRect.w))),
                                  static_cast<int>(std::lround(v.sy(s.startRect.y))), {150, 165, 200, 55}, 1);
                }
            }

            int const t1 = std::max(1, static_cast<int>(std::lround(lineMul)));
            int const t2 = std::max(2, static_cast<int>(std::lround(2.f * lineMul)));

            // 1. Circular hazards / saws
            if (s.radius > 0.f && (s.type == Hazard || s.type == AnimatedHazard)) {
                float const cx = v.sx(s.center.x);
                float const cy = v.sy(s.center.y);
                float const r = s.radius * v.scale;
                cv.fillCircle(cx, cy, r, {185, 34, 44, 100});
                cv.strokeCircle(cx, cy, r, {255, 78, 88, 245}, std::max(1.4f * lineMul, std::min(3.5f * lineMul, v.scale * 0.9f)));
                if (r >= 9.f) {
                    cv.strokeCircle(cx, cy, r * 0.25f, {255, 130, 135, 120}, 1.f * lineMul);
                    float const cr = 3.f * lineMul;
                    cv.drawLine(cx - cr, cy, cx + cr, cy, {255, 150, 155, 140}, 1.f * lineMul);
                    cv.drawLine(cx, cy - cr, cx, cy + cr, {255, 150, 155, 140}, 1.f * lineMul);
                }
                return;
            }

            // 2. Slopes
            if (s.type == Slope) {
                float const rx = s.rect.x, ry = s.rect.y, rw = s.rect.w, rh = s.rect.h;
                int const d = s.slopeDir;
                bool const wallLeft = (d >= 2 && d <= 4) || d == 6;
                bool const topSet = d >= 0 && d < 7 && ((0x6au >> static_cast<unsigned>(d)) & 1u) != 0;
                float const cx_c = wallLeft ? rx : rx + rw;
                float const ox_c = wallLeft ? rx + rw : rx;
                float const cy_c = topSet ? ry + rh : ry;
                float const oy_c = topSet ? ry : ry + rh;
                std::pair<float, float> poly[3] = {
                    {v.sx(cx_c), v.sy(cy_c)},
                    {v.sx(ox_c), v.sy(cy_c)},
                    {v.sx(cx_c), v.sy(oy_c)},
                };
                Color const fill = s.slopeHazard ? Color{185, 36, 46, 120} : Color{44, 56, 86, 185};
                Color const edge = s.slopeHazard ? Color{255, 82, 92, 245} : Color{112, 142, 204, 225};
                Color const hyp  = s.slopeHazard ? Color{255, 130, 130, 255} : Color{165, 200, 255, 255};
                cv.fillPoly(poly, 3, fill);
                cv.strokePoly(poly, 3, edge, 1.2f * lineMul);
                cv.drawLine(poly[1].first, poly[1].second, poly[2].first, poly[2].second, hyp, 1.8f * lineMul);
                return;
            }

            // 3. Solids & Breakables
            if (s.type == Solid || s.type == Breakable) {
                Color const fill = s.passable ? Color{48, 86, 108, 120} : Color{42, 54, 82, 185};
                Color const edge = s.passable ? Color{102, 210, 235, 220} : Color{112, 144, 206, 235};
                if (s.hasObb) {
                    std::pair<float, float> poly[4];
                    for (int i = 0; i < 4; ++i) poly[i] = {v.sx(s.obb.corner[i].x), v.sy(s.obb.corner[i].y)};
                    cv.fillPoly(poly, 4, fill);
                    cv.strokePoly(poly, 4, edge, 1.3f * lineMul);
                } else {
                    int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                    int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                    int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                    int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                    cv.fillRect(x0, y0, x1, y1, fill);
                    cv.strokeRect(x0, y0, x1, y1, edge, t1);
                    if (s.type == Breakable) {
                        cv.drawLine(static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1), static_cast<float>(y1), {150, 175, 220, 150}, 1.f * lineMul);
                        cv.drawLine(static_cast<float>(x0), static_cast<float>(y1), static_cast<float>(x1), static_cast<float>(y0), {150, 175, 220, 150}, 1.f * lineMul);
                    }
                }
                return;
            }

            // 4. Hazards (non-circular spikes/blocks)
            if (s.type == Hazard || s.type == AnimatedHazard) {
                Color const fill{190, 36, 46, 115};
                Color const edge{255, 76, 86, 245};
                if (s.hasObb) {
                    std::pair<float, float> poly[4];
                    for (int i = 0; i < 4; ++i) poly[i] = {v.sx(s.obb.corner[i].x), v.sy(s.obb.corner[i].y)};
                    cv.fillPoly(poly, 4, fill);
                    cv.strokePoly(poly, 4, edge, 1.5f * lineMul);
                } else {
                    int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                    int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                    int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                    int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                    cv.fillRect(x0, y0, x1, y1, fill);
                    cv.strokeRect(x0, y0, x1, y1, edge, t1);
                }
                return;
            }

            // 5. Orbs / Rings
            if (s.type == YellowJumpRing || s.type == PinkJumpRing || s.type == GravityRing || s.type == GreenRing ||
                s.type == DropRing || s.type == RedJumpRing || s.type == CustomRing || s.type == DashRing ||
                s.type == GravityDashRing || s.type == SpiderOrb || s.type == TeleportOrb) {
                Color col;
                char sym = 'O';
                orbStyle(s.type, col, sym);
                int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                cv.strokeRect(x0, y0, x1, y1, {col.r, col.g, col.b, 85}, t1);
                float const cx = v.sx(s.rect.midX());
                float const cy = v.sy(s.rect.midY());
                float const r = std::max(4.f * lineMul, std::min(s.rect.w, s.rect.h) * 0.36f * v.scale);
                Color const core = (s.type == DropRing) ? Color{18, 22, 32, 230} : Color{col.r, col.g, col.b, 95};
                cv.fillCircle(cx, cy, r, core);
                cv.strokeCircle(cx, cy, r, col, std::max(1.6f * lineMul, std::min(3.5f * lineMul, r * 0.18f)));
                if (s.type == DropRing || s.type == TeleportOrb) {
                    cv.strokeCircle(cx, cy, r * 0.55f, col, 1.3f * lineMul);
                } else if (s.type == DashRing || s.type == GravityDashRing) {
                    float const rad = -s.rot * 0.017453292f;
                    float const dx = std::cos(rad) * r * 0.55f;
                    float const dy = -std::sin(rad) * r * 0.55f;
                    cv.drawLine(cx - dx, cy - dy, cx + dx, cy + dy, {255, 255, 255, 240}, 1.8f * lineMul);
                } else if (s.type == SpiderOrb) {
                    cv.drawLine(cx, cy - r * 0.55f, cx, cy + r * 0.55f, {255, 255, 255, 230}, 1.6f * lineMul);
                } else {
                    cv.fillCircle(cx, cy, std::max(1.8f * lineMul, r * 0.32f), col);
                }
                return;
            }

            // 6. Pads
            if (s.type == YellowJumpPad || s.type == PinkJumpPad || s.type == GravityPad || s.type == RedJumpPad ||
                s.type == SpiderPad) {
                Color const col = padColor(s.type);
                int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                cv.fillRect(x0, y0, x1, y1, {col.r, col.g, col.b, 145});
                cv.strokeRect(x0, y0, x1, y1, col, t2);
                float const cx = 0.5f * (x0 + x1);
                float const cy = 0.5f * (y0 + y1);
                float const cw = std::max(3.f * lineMul, std::min(8.f * lineMul, (x1 - x0) * 0.25f));
                cv.drawLine(cx - cw, cy + 2.f * lineMul, cx, cy - 3.f * lineMul, {255, 255, 255, 230}, 1.5f * lineMul);
                cv.drawLine(cx, cy - 3.f * lineMul, cx + cw, cy + 2.f * lineMul, {255, 255, 255, 230}, 1.5f * lineMul);
                return;
            }

            // 7. Coins / Collectibles
            if (s.type == SecretCoin || s.type == UserCoin || s.type == Collectible) {
                float const cx = v.sx(s.rect.midX());
                float const cy = v.sy(s.rect.midY());
                float const r = std::max(4.f * lineMul, std::min(s.rect.w, s.rect.h) * 0.42f * v.scale);
                Color const gold = (s.type == SecretCoin) ? Color{255, 215, 50, 245} : Color{210, 225, 245, 235};
                cv.fillCircle(cx, cy, r, {gold.r, gold.g, gold.b, 90});
                cv.strokeCircle(cx, cy, r, gold, 1.8f * lineMul);
                return;
            }

            // 8. Portals & Speed Portals
            Color col;
            char const* tag = nullptr;
            portalStyle(s.type, s.id, col, tag);
            Color const fill{col.r, col.g, col.b, 50};
            if (s.hasObb) {
                std::pair<float, float> poly[4];
                for (int i = 0; i < 4; ++i) poly[i] = {v.sx(s.obb.corner[i].x), v.sy(s.obb.corner[i].y)};
                cv.fillPoly(poly, 4, fill);
                cv.strokePoly(poly, 4, col, 2.f * lineMul);
            } else {
                int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                cv.fillRect(x0, y0, x1, y1, fill);
                cv.strokeRect(x0, y0, x1, y1, col, t2);
            }
            if (tag && v.scale >= 0.35f) {
                int const ts = std::max(1, static_cast<int>(std::floor(lineMul)));
                int const tw = cv.measureText(tag, ts);
                int const th = 7 * ts;
                int const tx = static_cast<int>(std::lround(v.sx(s.rect.midX()))) - tw / 2;
                int const ry0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                int const ry1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                int const ty = (ry1 - ry0 >= th + 10) ? (ry0 + 4) : (ry0 - th - 3);
                cv.fillRect(tx - 2, ty - 2, tx + tw + 2, ty + th + 1, {10, 12, 18, 200});
                cv.drawText(tx, ty, tag, col, ts, false);
            }
        }

        // Fast 1px stamped hitbox trail element (all 3 hitboxes: Red hazard, Amber rotated, Blue solid)
        inline void drawHitboxStampFast(Canvas& cv, View const& v, HitboxStamp const& st, uint8_t alpha) {
            int const ox0 = static_cast<int>(std::lround(v.sx(st.outer.x)));
            int const oy0 = static_cast<int>(std::lround(v.sy(st.outer.y + st.outer.h)));
            int const ox1 = static_cast<int>(std::lround(v.sx(st.outer.x + st.outer.w)));
            int const oy1 = static_cast<int>(std::lround(v.sy(st.outer.y)));
            cv.strokeRect(ox0, oy0, ox1, oy1, {255, 58, 78, alpha}, 1);

            std::pair<float, float> poly[4];
            for (int i = 0; i < 4; ++i) poly[i] = {v.sx(st.obb.corner[i].x), v.sy(st.obb.corner[i].y)};
            cv.strokePolyFast(poly, 4, {255, 198, 48, static_cast<uint8_t>(std::max(1, alpha * 85 / 100))});

            int const ix0 = static_cast<int>(std::lround(v.sx(st.inner.x)));
            int const iy0 = static_cast<int>(std::lround(v.sy(st.inner.y + st.inner.h)));
            int const ix1 = static_cast<int>(std::lround(v.sx(st.inner.x + st.inner.w)));
            int const iy1 = static_cast<int>(std::lround(v.sy(st.inner.y)));
            cv.strokeRect(ix0, iy0, ix1, iy1, {88, 224, 255, alpha}, 1);
        }

        // Draws all 3 exact player hitboxes:
        //   1) Hazard AABB (playerRect)        -> Red
        //   2) Rotated Hazard OBB (playerObb)  -> Amber/Yellow
        //   3) Solid Inner Box (playerInner)   -> Cyan-Blue
        inline void drawPlayer3Hitboxes(Canvas& cv, View const& v, sim::Player const& p, char const* tag = nullptr,
                                        float alphaScale = 1.f, float lineMul = 1.f, float thicknessPx = 3.f) {
            sim::Rect const outer = sim::playerRect(p);
            sim::OBB const obb = makePlayerObb(p);
            sim::Rect const inner = sim::playerInnerRect(p);

            auto sc = [&](uint8_t a) -> uint8_t {
                return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(a * alphaScale)), 1, 255));
            };
            float const tF = std::max(0.5f, thicknessPx);
            int const thick = std::max(1, static_cast<int>(std::lround(tF)));

            int const ox0 = static_cast<int>(std::lround(v.sx(outer.x)));
            int const oy0 = static_cast<int>(std::lround(v.sy(outer.y + outer.h)));
            int const ox1 = static_cast<int>(std::lround(v.sx(outer.x + outer.w)));
            int const oy1 = static_cast<int>(std::lround(v.sy(outer.y)));
            cv.fillRect(ox0, oy0, ox1, oy1, {255, 55, 75, sc(38)});
            cv.strokeRect(ox0, oy0, ox1, oy1, {255, 58, 78, sc(255)}, thick);

            std::pair<float, float> poly[4];
            for (int i = 0; i < 4; ++i) poly[i] = {v.sx(obb.corner[i].x), v.sy(obb.corner[i].y)};
            cv.strokePoly(poly, 4, {255, 198, 48, sc(245)}, tF);

            int const ix0 = static_cast<int>(std::lround(v.sx(inner.x)));
            int const iy0 = static_cast<int>(std::lround(v.sy(inner.y + inner.h)));
            int const ix1 = static_cast<int>(std::lround(v.sx(inner.x + inner.w)));
            int const iy1 = static_cast<int>(std::lround(v.sy(inner.y)));
            cv.fillRect(ix0, iy0, ix1, iy1, {56, 200, 255, sc(115)});
            cv.strokeRect(ix0, iy0, ix1, iy1, {88, 224, 255, sc(255)}, thick);

            if (tag) {
                int const ts = std::max(1, static_cast<int>(std::floor(lineMul)));
                int const th = 7 * ts;
                int const tx = ox0;
                int const ty = oy0 - th - 4;
                int const tw = cv.measureText(tag, ts);
                cv.fillRect(tx - 2, ty - 2, tx + tw + 2, ty + th + 1, {10, 12, 18, 210});
                cv.drawText(tx, ty, tag, {245, 250, 255, 255}, ts, false);
            }
        }

        inline std::string swiftTag(std::string_view seq) {
            std::string out;
            out.reserve(seq.size());
            for (char c : seq) out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            return out;
        }

        // Crisp upward (click/press) or downward (release) triangle marker on the trajectory
        inline void drawClickMarker(Canvas& cv, float x, float y, bool isPress, bool isP2, float sz = 1.f, float alphaScale = 1.f) {
            auto sc = [&](uint8_t a) -> uint8_t {
                return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(a * alphaScale)), 1, 255));
            };
            float const r = 4.2f * sz;
            float const h = 6.2f * sz;
            // Offset press slightly up and release slightly down so 1-tick taps stay visually separated
            float const cy = isPress ? (y - 2.4f * sz) : (y + 2.4f * sz);
            std::pair<float, float> tri[3];
            if (isPress) {
                tri[0] = {x, cy - h * 0.62f};
                tri[1] = {x - r, cy + h * 0.38f};
                tri[2] = {x + r, cy + h * 0.38f};
            } else {
                tri[0] = {x, cy + h * 0.62f};
                tri[1] = {x - r, cy - h * 0.38f};
                tri[2] = {x + r, cy - h * 0.38f};
            }
            Color const fill = isPress
                ? (isP2 ? Color{70, 245, 255, sc(250)} : Color{60, 255, 130, sc(250)})
                : (isP2 ? Color{255, 185, 80, sc(245)} : Color{255, 142, 42, sc(245)});
            Color const outline{10, 14, 22, sc(235)};
            cv.fillPoly(tri, 3, fill);
            cv.strokePoly(tri, 3, outline, std::max(1.f, 1.15f * sz));
        }

        // Bold magenta diamond + halo + sequence badge for swift clicks (impossible to miss in image & video!)
        inline void drawSwiftMarker(Canvas& cv, float x, float y, std::string_view seq, bool isP2, float sz = 1.f,
                                    float alphaScale = 1.f, float pulse = -1.f, float labelOffsetY = 0.f) {
            auto sc = [&](uint8_t a) -> uint8_t {
                return static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(a * alphaScale)), 1, 255));
            };
            // Expanding shockwave ring in video right after the player performs a swift click
            if (pulse >= 0.f && pulse <= 1.f) {
                float const pr = (9.f + 26.f * pulse) * sz;
                uint8_t const pa = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(235.f * (1.f - pulse))), 1, 255));
                cv.strokeCircle(x, y, pr, {255, 80, 240, pa}, std::max(1.4f, 2.2f * sz * (1.f - 0.4f * pulse)));
            }
            float const r = 6.2f * sz;
            cv.strokeCircle(x, y, r * 1.55f, {255, 72, 238, sc(190)}, std::max(1.2f, 1.4f * sz));
            std::pair<float, float> dia[4] = {
                {x, y - r},
                {x + r, y},
                {x, y + r},
                {x - r, y},
            };
            cv.fillPoly(dia, 4, {255, 58, 232, sc(245)});
            cv.strokePoly(dia, 4, {14, 10, 24, sc(245)}, std::max(1.1f, 1.3f * sz));
            float const ri = r * 0.42f;
            std::pair<float, float> innerDia[4] = {
                {x, y - ri},
                {x + ri, y},
                {x, y + ri},
                {x - ri, y},
            };
            cv.fillPoly(innerDia, 4, {255, 240, 255, sc(250)});

            if (!seq.empty()) {
                int const ts = std::max(1, static_cast<int>(std::floor(sz)));
                std::string badge = std::string(isP2 ? "P2:" : "SW:") + swiftTag(seq);
                int const tw = cv.measureText(badge, ts);
                int const th = 7 * ts;
                int const pad = 2 * ts;
                int const bx = static_cast<int>(std::lround(x)) - tw / 2;
                int const dir = isP2 ? 1 : -1;
                int const by = static_cast<int>(std::lround(y + dir * (r * 2.1f + 4.f * sz) + labelOffsetY)) - (dir < 0 ? th : 0);
                cv.fillRect(bx - pad - 1, by - pad, bx + tw + pad + 1, by + th + pad, {26, 10, 34, sc(225)});
                cv.strokeRect(bx - pad - 1, by - pad, bx + tw + pad + 1, by + th + pad, {255, 85, 240, sc(240)}, 1);
                cv.drawText(bx, by, badge, {255, 190, 255, sc(255)}, ts, false);
            }
        }

        // Compact player gamemode + size + gravity + HOLD/TAP/SWIFT pill in the dedicated top HUD bar
        inline int drawModePill(Canvas& cv, int rightX, int y, int h, int textScale, char const* label,
                                sim::Player const& p, bool holding, bool tappedInFrame, std::string_view swiftActive,
                                int maxW, int badgeInset) {
            ModeInfo const mi = modeInfoOf(p);
            std::string txt = std::string(label) + ":" + mi.name;
            if (p.vehicleSize < 1.f) txt += " MINI";
            txt += p.isUpsideDown ? " G+" : " G-";

            std::string badgeTxt;
            Color badgeFill, badgeBorder, badgeTextCol;
            if (!swiftActive.empty()) {
                badgeTxt = "SW:" + std::string(swiftActive);
                badgeFill = {128, 18, 118, 255};
                badgeBorder = {255, 90, 245, 255};
                badgeTextCol = {255, 210, 255, 255};
            } else if (holding) {
                badgeTxt = "HOLD";
                badgeFill = {24, 105, 58, 255};
                badgeBorder = {46, 240, 125, 255};
                badgeTextCol = {46, 240, 125, 255};
            } else if (tappedInFrame) {
                badgeTxt = "TAP";
                badgeFill = {76, 98, 24, 255};
                badgeBorder = {190, 250, 75, 255};
                badgeTextCol = {215, 255, 115, 255};
            } else {
                badgeTxt = "--";
                badgeFill = {28, 34, 48, 255};
                badgeBorder = {95, 108, 138, 200};
                badgeTextCol = {95, 108, 138, 200};
            }

            int const holdW = std::max(cv.measureText("SW:HR", textScale), cv.measureText(badgeTxt, textScale));
            int const pad = 6 * textScale;
            int const accentW = 4 * textScale;
            int const frameW = accentW + holdW + pad * 3 + 4 * textScale;
            while (!txt.empty() && frameW + cv.measureText(txt, textScale) > maxW) txt.pop_back();
            int const boxW = frameW + cv.measureText(txt, textScale);
            int const x0 = rightX - boxW;
            int const textY = y + (h - 7 * textScale) / 2;

            cv.fillRect(x0, y, rightX, y + h - 1, {18, 23, 36, 255});
            Color const pillBorder = !swiftActive.empty() ? Color{255, 90, 245, 245} : Color{mi.color.r, mi.color.g, mi.color.b, 225};
            cv.strokeRect(x0, y, rightX, y + h - 1, pillBorder, std::max(1, textScale));
            cv.fillRect(x0 + 1, y + 1, x0 + accentW, y + h - 2, mi.color);
            cv.drawText(x0 + accentW + pad, textY, txt, {245, 248, 255, 255}, textScale, false);

            int const hx0 = rightX - holdW - pad - 2 * textScale;
            int const hx1 = rightX - 3 * textScale;
            cv.fillRect(hx0, y + badgeInset, hx1, y + h - 1 - badgeInset, badgeFill);
            // a low pill has no room for a border around the 7 pixel text
            if (h - 2 * badgeInset >= 11 * textScale) cv.strokeRect(hx0, y + badgeInset, hx1, y + h - 1 - badgeInset, badgeBorder, 1);
            int const htx = hx0 + ((hx1 - hx0) - cv.measureText(badgeTxt, textScale)) / 2;
            cv.drawText(htx, textY, badgeTxt, badgeTextCol, textScale, false);
            return x0;
        }

        // Dedicated top + bottom HUD bars (outside the 16:9 gameplay viewport!)
        inline void drawVideoHudBars(Canvas& cv, int topH, int botY, int botH, sim::Game const& g, sim::World const& w,
                                     int tick, double tps, uint8_t btn, bool tap1, bool tap2,
                                     std::string_view swift1, std::string_view swift2,
                                     bool showHitboxes, bool showInputs, bool hitboxTrail, int trailFreq,
                                     double trailIntervalSec = 0.0) {
            cv.resetClip();
            int const s1 = std::max(1, topH / 34);  // 1 at 720p, 2 at 1080p/1440p, 4 at 2160p, 9 at 4320p
            int const pad = 8 * s1;

            // Dedicated top bar background & divider
            cv.fillRect(0, 0, cv.w - 1, topH - 1, {11, 14, 22, 255});
            cv.fillRect(0, topH - std::max(1, s1), cv.w - 1, topH - 1, {55, 70, 100, 255});

            // Dedicated bottom bar background & divider
            cv.fillRect(0, botY, cv.w - 1, cv.h - 1, {11, 14, 22, 255});
            cv.fillRect(0, botY, cv.w - 1, botY + std::max(1, s1) - 1, {55, 70, 100, 255});

            double const pct = std::clamp(100.0 * static_cast<double>(g.p1.x) / std::max(1.0f, w.length), 0.0, 100.0);

            // Top-center: the progress bar. Its place depends on the canvas only; the texts around it get the room that is left.
            int const barW = cv.w / 4;
            int const barX = (cv.w - barW) / 2;
            int const pctX = barX + barW + pad;
            int const leftMaxW = barX - pad * 3;
            int const rightMaxW = cv.w - pad - (pctX + cv.measureText("100.0000%", s1) + pad);

            // Top-left: level name, tick, TPS, coords, clearance (% is displayed to 4 decimals next to progress bar)
            auto const fitText = [&](std::string t, int maxW, bool dots) {
                if (cv.measureText(t, s1) <= maxW) return t;
                while (!t.empty() && cv.measureText(dots ? t + ".." : t, s1) > maxW) t.pop_back();
                return dots && !t.empty() ? t + ".." : t;
            };
            char line1[80];
            std::snprintf(line1, sizeof line1, "T:%d  %.0f TPS", tick, tps);
            // room for a 6 digit tick, so that the name does not change length while the macro plays
            char widest[80];
            std::snprintf(widest, sizeof widest, "  T:000000  %.0f TPS", tps);
            std::string const name = fitText(w.levelName.empty() ? "LEVEL" : w.levelName, leftMaxW - cv.measureText(widest, s1), true);
            std::string const top1 = fitText(name.empty() ? std::string(line1) : name + "  " + line1, leftMaxW, false);
            char line2[160];
            if (g.hazGap < 1e4f)
                std::snprintf(line2, sizeof line2, "X:%.0f Y:%.0f  GAP:%.1fPX%s", g.p1.x, g.p1.y, g.hazGap,
                              g.isDualMode ? (g.twoPlayerMode ? "  2P-DUAL" : "  DUAL") : "");
            else
                std::snprintf(line2, sizeof line2, "X:%.0f Y:%.0f%s", g.p1.x, g.p1.y,
                              g.isDualMode ? (g.twoPlayerMode ? "  2P-DUAL" : "  DUAL") : "");
            int const lineH = 7 * s1;
            int const y1 = (topH - (lineH * 2 + 5 * s1)) / 2;
            cv.drawText(pad, y1, top1, {240, 246, 255, 255}, s1, false);
            Color const gapCol = (g.hazGap < 2.f) ? Color{255, 95, 100, 255} : Color{170, 192, 224, 255};
            cv.drawText(pad, y1 + lineH + 5 * s1, fitText(line2, leftMaxW, false), gapCol, s1, false);

            // Top-right: gamemode pills, in dual mode side by side or, on a small canvas, one above the other
            int const pillS = std::max(1, topH / 36);
            int const pillH = std::min(topH - 8 * s1, 7 * pillS + 14 * pillS);
            int const pillY = (topH - pillH) / 2;
            int const right = cv.w - pad;
            bool const hold1 = (btn & 1u) != 0 || g.p1Btn;
            if (g.isDualMode) {
                bool const hold2 = g.twoPlayerMode ? ((btn & 2u) != 0 || g.p2Btn) : hold1;
                bool const tapped2 = g.twoPlayerMode ? tap2 : tap1;
                std::string_view const sw2 = g.twoPlayerMode ? swift2 : swift1;
                int const widestPill = cv.measureText("P2:SPIDER MINI G+", pillS) + cv.measureText("SW:HR", pillS) + 26 * pillS;
                if (widestPill * 2 + pad <= rightMaxW) {
                    int const halfW = (rightMaxW - pad) / 2;
                    int const p2Left = drawModePill(cv, right, pillY, pillH, pillS, "P2", g.p2, hold2, tapped2, sw2, halfW, 3 * pillS);
                    drawModePill(cv, p2Left - pad, pillY, pillH, pillS, "P1", g.p1, hold1, tap1, swift1, halfW, 3 * pillS);
                } else {
                    int const gap = std::max(1, pillS);
                    int const rowH = (topH - s1 - gap * 3) / 2;
                    drawModePill(cv, right, gap, rowH, pillS, "P1", g.p1, hold1, tap1, swift1, rightMaxW, pillS);
                    drawModePill(cv, right, gap * 2 + rowH, rowH, pillS, "P2", g.p2, hold2, tapped2, sw2, rightMaxW, pillS);
                }
            } else {
                drawModePill(cv, right, pillY, pillH, pillS, "P1", g.p1, hold1, tap1, swift1, rightMaxW, 3 * pillS);
            }

            char pctBuf[32];
            std::snprintf(pctBuf, sizeof pctBuf, "%.4f%%", pct);
            int const barH = std::max(8, 8 * s1);
            int const barY = (topH - barH) / 2;
            cv.fillRect(barX, barY, barX + barW, barY + barH, {20, 26, 40, 255});
            int const fillW = static_cast<int>(std::lround(barW * (pct / 100.0)));
            Color const barCol = g.died ? Color{255, 72, 82, 255} : Color{46, 235, 125, 255};
            if (fillW > 0) cv.fillRect(barX + 1, barY + 1, barX + fillW - 1, barY + barH - 1, barCol);
            cv.strokeRect(barX, barY, barX + barW, barY + barH, {105, 125, 160, 230}, 1);
            cv.drawText(pctX, (topH - 7 * s1) / 2, pctBuf, {240, 246, 255, 255}, s1, false);

            // Bottom bar: legend on left (hitboxes + click/rel/swift icons), status on right
            int const bs = std::max(1, botH / 21);
            int const bty = botY + (botH - 7 * bs) / 2;
            float const bcy = botY + botH * 0.5f;
            int cx = pad;
            if (showHitboxes) {
                auto swatch = [&](Color col, char const* name, Color txtCol) {
                    int const sw = 7 * bs;
                    cv.fillRect(cx, bty, cx + sw, bty + 7 * bs, col);
                    cx += sw + 3 * bs;
                    cv.drawText(cx, bty, name, txtCol, bs, false);
                    cx += cv.measureText(name, bs) + 8 * bs;
                };
                swatch({255, 58, 78, 255}, "HAZ", {255, 150, 160, 255});
                swatch({255, 198, 48, 255}, "ROT", {255, 224, 135, 255});
                swatch({88, 224, 255, 255}, "SOL", {160, 235, 255, 255});
            }
            if (showInputs) {
                cv.drawText(cx, bty, "|", {95, 112, 145, 255}, bs, false);
                cx += 9 * bs;
                float const isz = static_cast<float>(bs) * 0.85f;
                drawClickMarker(cv, static_cast<float>(cx + 4 * bs), bcy + 2.f * isz, true, false, isz);
                cx += 10 * bs;
                cv.drawText(cx, bty, "CLICK", {115, 255, 165, 255}, bs, false);
                cx += cv.measureText("CLICK", bs) + 8 * bs;

                drawClickMarker(cv, static_cast<float>(cx + 4 * bs), bcy - 2.f * isz, false, false, isz);
                cx += 10 * bs;
                cv.drawText(cx, bty, "REL", {255, 185, 110, 255}, bs, false);
                cx += cv.measureText("REL", bs) + 8 * bs;

                drawSwiftMarker(cv, static_cast<float>(cx + 5 * bs), bcy, "", false, isz * 0.72f);
                cx += 12 * bs;
                cv.drawText(cx, bty, "SWIFT", {255, 150, 250, 255}, bs, false);
                cx += cv.measureText("SWIFT", bs) + 8 * bs;
            }
            char rightNote[96];
            if (g.died)
                std::snprintf(rightNote, sizeof rightNote, "DEAD (UID %d) AT TICK %d", g.killerUid, tick);
            else if (g.completed)
                std::snprintf(rightNote, sizeof rightNote, "LEVEL COMPLETE");
            else if (showHitboxes && hitboxTrail && trailIntervalSec > 0.0)
                std::snprintf(rightNote, sizeof rightNote, "HITBOX TRAIL: %.2fS", trailIntervalSec);
            else if (showHitboxes && hitboxTrail)
                std::snprintf(rightNote, sizeof rightNote, "HITBOX TRAIL: 1/%d TICK%s", trailFreq, trailFreq == 1 ? "" : "S");
            else
                rightNote[0] = '\0';
            if (rightNote[0]) {
                Color const rc = g.died ? Color{255, 95, 100, 255}
                               : g.completed ? Color{70, 245, 140, 255}
                               : Color{160, 180, 210, 255};
                int const rw = cv.measureText(rightNote, bs);
                cv.drawText(cv.w - pad - rw, bty, rightNote, rc, bs, false);
            }
        }

        // Resolves [startTick, endTick] from pct or tick overrides
        inline void resolveRange(std::vector<float> const& xs, float length, RenderOptions const& opt, int& outStart, int& outEnd) {
            int const n = static_cast<int>(xs.size());
            outStart = 0;
            outEnd = std::max(0, n - 1);
            if (opt.fromTick >= 0) outStart = std::clamp(opt.fromTick, 0, outEnd);
            else if (opt.fromPct >= 0.0 && length > 0.f) {
                float const targetX = static_cast<float>(opt.fromPct * 0.01 * length);
                auto it = std::lower_bound(xs.begin(), xs.end(), targetX);
                outStart = static_cast<int>(std::clamp<ptrdiff_t>(it - xs.begin(), 0, outEnd));
            }
            if (opt.toTick >= 0) outEnd = std::clamp(opt.toTick, outStart, std::max(0, n - 1));
            else if (opt.toPct >= 0.0 && length > 0.f) {
                float const targetX = static_cast<float>(opt.toPct * 0.01 * length);
                auto it = std::upper_bound(xs.begin(), xs.end(), targetX);
                outEnd = static_cast<int>(std::clamp<ptrdiff_t>(it - xs.begin(), outStart, std::max(0, n - 1)));
            }
        }

    }  // namespace detail

    // Parses a range token: either "30%" (percentage) or "12000" (tick)
    inline void parseBound(char const* arg, double& outPct, int& outTick) {
        if (!arg || !*arg) return;
        size_t const len = std::strlen(arg);
        if (arg[len - 1] == '%') {
            outPct = std::atof(arg);
            outTick = -1;
        } else {
            outTick = std::atoi(arg);
            outPct = -1.0;
        }
    }

    // Parses video resolution token: "720", "1080p", "1440", "2160", "4k", "4320", "8k", or "WxH"
    inline void parseResolution(char const* arg, RenderOptions& opt) {
        if (!arg || !*arg) return;
        std::string s(arg);
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (auto const x = s.find('x'); x != std::string::npos) {
            opt.width = std::atoi(s.substr(0, x).c_str());
            opt.height = std::atoi(s.substr(x + 1).c_str());
            return;
        }
        if (s == "2k") { opt.resolution = 1440; return; }
        if (s == "4k") { opt.resolution = 2160; return; }
        if (s == "8k") { opt.resolution = 4320; return; }
        int const v = std::atoi(s.c_str());
        if (v >= 240) opt.resolution = v;
    }

    // Renders a horizontally long panoramic PNG covering the whole level (or the requested [from, to] slice).
    // Dedicated top & bottom HUD bars ensure zero UI ever covers gameplay.
    inline bool renderImage(sim::Game const& start, std::vector<uint8_t> const& plan, RenderOptions const& opt) {
        using namespace detail;
        if (!start.world || opt.imagePath.empty()) return false;
        sim::World const& w = *start.world;

        struct Sample {
            int tick = 0;
            float x1 = 0.f, y1 = 0.f;
            float x2 = 0.f, y2 = 0.f;
            bool dual = false;
            uint8_t btn = 0;
            uint16_t modeKey1 = 0, modeKey2 = 0;
            sim::Player p1{};
            sim::Player p2{};
        };

        sim::Game startMut = start;
        std::vector<int> dynIdx;
        std::vector<float> dynBestDist;
        std::vector<ObjSnap> dynBestSnap;
        for (size_t i = 0; i < w.objs.size(); ++i) {
            sim::Obj const& o = w.objs[i];
            if (!isRenderableObject(o)) continue;
            if (o.movable || o.toggleable) {
                dynIdx.push_back(static_cast<int>(i));
                dynBestDist.push_back(1e30f);
                dynBestSnap.push_back(snapshotObj(startMut, static_cast<int>(i)));
            }
        }

        std::vector<Sample> samples;
        std::vector<float> sampleX;
        bool everDual = start.isDualMode;
        bool endedDead = false;

        if (!plan.empty()) {
            sim::Game g = start;
            samples.reserve(plan.size() + 1);
            sampleX.reserve(plan.size() + 1);
            for (size_t t = 0; t <= plan.size(); ++t) {
                uint8_t const b = t < plan.size() ? plan[t] : 0;
                Sample s;
                s.tick = static_cast<int>(t);
                s.x1 = g.p1.x; s.y1 = g.p1.y;
                s.x2 = g.p2.x; s.y2 = g.p2.y;
                s.dual = g.isDualMode;
                s.btn = b;
                s.modeKey1 = modeStateKey(g.p1, g.isDualMode);
                s.modeKey2 = modeStateKey(g.p2, g.isDualMode);
                s.p1 = g.p1;
                s.p2 = g.p2;
                if (g.isDualMode) everDual = true;
                samples.push_back(s);
                sampleX.push_back(g.p1.x);

                if (!dynIdx.empty() && ((t & 3u) == 0 || t == plan.size() || g.died || g.completed)) {
                    for (size_t di = 0; di < dynIdx.size(); ++di) {
                        int const idx = dynIdx[di];
                        sim::GObj go = g.obj(idx);
                        float const ox = go.getRealPosition().x;
                        float d = std::fabs(g.p1.x - ox);
                        if (g.isDualMode) d = std::min(d, std::fabs(g.p2.x - ox));
                        if (d < dynBestDist[di]) {
                            dynBestDist[di] = d;
                            dynBestSnap[di] = snapshotObj(g, idx);
                        }
                    }
                }
                if (g.died || g.completed || t == plan.size()) {
                    endedDead = g.died;
                    break;
                }
                opt.seed.beforeTick(g);
                sim::stepTick(g, b);
            }
        }

        int fullS0 = 0, fullS1 = 0;
        float fullXMin = 0.f, fullXMax = std::max(600.f, w.length);
        if (!samples.empty()) {
            resolveRange(sampleX, w.length, opt, fullS0, fullS1);
            fullXMin = std::max(0.f, samples[fullS0].x1 - 90.f);
            fullXMax = samples[fullS1].x1 + 120.f;
            if (opt.fromPct < 0.0 && opt.fromTick < 0) fullXMin = 0.f;
            if (opt.toPct < 0.0 && opt.toTick < 0) fullXMax = std::max(fullXMax, w.length + 60.f);
        } else {
            if (opt.fromPct >= 0.0) fullXMin = static_cast<float>(opt.fromPct * 0.01 * w.length);
            if (opt.toPct >= 0.0) fullXMax = static_cast<float>(opt.toPct * 0.01 * w.length);
        }
        if (fullXMax < fullXMin + 120.f) fullXMax = fullXMin + 120.f;

        // Pre-snapshot static objects once so multi-tile splitting is fast and exact
        std::vector<ObjSnap> staticSnaps;
        staticSnaps.reserve(w.objs.size());
        for (size_t i = 0; i < w.objs.size(); ++i) {
            sim::Obj const& o = w.objs[i];
            if (!isRenderableObject(o) || o.movable || o.toggleable) continue;
            ObjSnap snap = snapshotObj(startMut, static_cast<int>(i));
            if (!snap.disabled) staticSnaps.push_back(snap);
        }

        // Camera tile descriptor:
        // - Unsplit mode: 1 panoramic slice covering [fullXMin, fullXMax] with tight vertical bounds.
        // - Split mode (--split): equal-resolution in-game 16:9 camera tiles (16:10 with HUD bars) across the range!
        struct Tile {
            float xMin = 0.f, xMax = 600.f;
            float yMin = 0.f, yMax = 340.f;
            float scale = 1.f;
            int imgW = 1280, gameH = 720, topBand = 52, botBand = 28;
            int s0 = 0, s1 = 0;
            bool hasSamples = false;
            bool partDual = false;
        };

        std::vector<Tile> tiles;
        bool const explicitDensity = (opt.pxPerCoord > 0.0 || opt.pxPerBlock > 0.0);

        if (opt.splitImage) {
            // Fixed equal resolution for EVERY split image:
            //   gameplay viewport = exact 16:9 (controlled by --res, --width/--height, or --ppb/--ppc)
            //   total image       = exact 16:10 when HUD is enabled so zero UI covers the 16:9 gameplay!
            float const camWorldH = 340.f / std::max(0.1f, static_cast<float>(opt.zoom));

            int gameH = 0, tileW = 0;
            if (opt.width > 0 || opt.height > 0) {
                gameH = (opt.height > 0 ? opt.height : ((opt.width * 9) / 16)) & ~1;
                tileW = (opt.width > 0 ? opt.width : ((gameH * 16) / 9)) & ~1;
            } else if (explicitDensity) {
                float const densScale = opt.pxPerCoord > 0.0 ? static_cast<float>(opt.pxPerCoord * opt.zoom)
                                                             : static_cast<float>((opt.pxPerBlock / 30.0) * opt.zoom);
                gameH = std::max(240, static_cast<int>(std::lround(camWorldH * densScale))) & ~1;
                tileW = std::max(426, static_cast<int>(std::lround(gameH * (16.0 / 9.0)))) & ~1;
            } else {
                gameH = std::max(240, opt.resolution) & ~1;
                tileW = ((gameH * 16) / 9) & ~1;
            }
            int topBand = 0, botBand = 0;
            if (opt.showHud) {
                int const total1610 = ((tileW * 10) / 16) & ~1;
                int const extraH = std::max(64, total1610 - gameH) & ~1;
                topBand = ((extraH * 65) / 100) & ~1;
                botBand = extraH - topBand;
            }
            float const fixedScale = static_cast<float>(gameH) / camWorldH;
            float const fixedWorldW = static_cast<float>(tileW) / fixedScale;

            // Walk across [fullXMin, fullXMax] generating contiguous 16:9 camera tiles.
            // Normally each tile advances by a full 16:9 camera width (fixedWorldW). If a steep climb or
            // teleport would leave the vertical camera bounds within one width, cut earlier so the next
            // camera tile shifts Y to keep every tick of the player's path inside frame!
            float curX = fullXMin;
            int idxCursor = fullS0;
            while (curX < fullXMax - 1.f) {
                float nextX = curX + fixedWorldW;
                if (fullXMax - nextX < fixedWorldW * 0.05f && nextX < fullXMax) {
                    // Avoid a tiny trailing sliver: keep fixed width ending right past fullXMax
                }
                int lo = fullS1 + 1, hi = fullS0 - 1;
                float trajYMin = 1e9f, trajYMax = -1e9f;
                bool partDual = false;

                if (!samples.empty()) {
                    while (idxCursor < fullS1 && samples[idxCursor].x1 < curX) ++idxCursor;
                    int i = idxCursor;
                    float const maxVertSpan = camWorldH - 72.f;
                    for (; i <= fullS1; ++i) {
                        float const px = samples[i].x1;
                        if (px > nextX) break;
                        float yLoNew = std::min(trajYMin, samples[i].y1);
                        float yHiNew = std::max(trajYMax, samples[i].y1);
                        if (samples[i].dual) {
                            yLoNew = std::min(yLoNew, samples[i].y2);
                            yHiNew = std::max(yHiNew, samples[i].y2);
                        }
                        // Only cut horizontally early if we already covered at least 35% of a screen width
                        if (lo <= hi && (yHiNew - yLoNew) > maxVertSpan && (px - curX) >= fixedWorldW * 0.35f) {
                            nextX = px;
                            break;
                        }
                        trajYMin = yLoNew;
                        trajYMax = yHiNew;
                        if (i < lo) lo = i;
                        if (i > hi) hi = i;
                        if (samples[i].dual) partDual = true;
                    }
                    idxCursor = std::max(fullS0, hi);
                }

                Tile t;
                t.imgW = tileW;
                t.gameH = gameH;
                t.topBand = topBand;
                t.botBand = botBand;
                t.partDual = partDual;
                t.hasSamples = (lo <= hi);
                t.s0 = t.hasSamples ? std::max(fullS0, lo - 1) : fullS0;
                t.s1 = t.hasSamples ? std::min(fullS1, hi + 1) : fullS1;

                // Keep exact fixed 16:9 camera dimensions; if an individual tick's dual split exceeds camWorldH,
                // zoom out slightly for that tile only while keeping the EXACT same pixel resolution!
                float tileScale = fixedScale;
                float tileWorldH = camWorldH;
                float tileWorldW = fixedWorldW;
                if (t.hasSamples && (trajYMax - trajYMin + 72.f) > camWorldH) {
                    tileWorldH = trajYMax - trajYMin + 84.f;
                    tileScale = static_cast<float>(gameH) / tileWorldH;
                    tileWorldW = static_cast<float>(tileW) / tileScale;
                }
                t.scale = tileScale;

                // Center X on [curX, nextX] if cut early, otherwise exact contiguous [curX, curX + tileWorldW]
                if (nextX - curX < tileWorldW - 1.f && nextX < fullXMax) {
                    float const midX = 0.5f * (curX + nextX);
                    t.xMin = std::max(0.f, midX - 0.5f * tileWorldW);
                    t.xMax = t.xMin + tileWorldW;
                } else {
                    t.xMin = curX;
                    t.xMax = curX + tileWorldW;
                }

                // Frame camera Y on player path (or visible objects when map-only), keeping floor cleanly anchored
                float camY = 0.5f * tileWorldH - 25.f;
                if (t.hasSamples && trajYMin <= trajYMax) {
                    camY = 0.5f * (trajYMin + trajYMax);
                } else {
                    float oyLo = 1e9f, oyHi = -1e9f;
                    for (ObjSnap const& s : staticSnaps) {
                        if (s.rect.maxX() < t.xMin || s.rect.x > t.xMax) continue;
                        if (s.rect.y + s.rect.h < -60.f) continue;
                        oyLo = std::min(oyLo, s.rect.y);
                        oyHi = std::max(oyHi, s.rect.y + s.rect.h);
                    }
                    if (oyLo <= oyHi) camY = 0.5f * (oyLo + oyHi);
                }
                t.yMin = camY - 0.5f * tileWorldH;
                if (t.yMin < -30.f) t.yMin = -30.f;
                t.yMax = t.yMin + tileWorldH;

                // Expand sample draw bounds to cover the full rendered tile [t.xMin, t.xMax]
                if (!samples.empty()) {
                    int dLo = fullS1 + 1, dHi = fullS0 - 1;
                    for (int i = fullS0; i <= fullS1; ++i) {
                        bool const in1 = (samples[i].x1 >= t.xMin && samples[i].x1 <= t.xMax);
                        bool const in2 = samples[i].dual && (samples[i].x2 >= t.xMin && samples[i].x2 <= t.xMax);
                        if (in1 || in2) {
                            if (i < dLo) dLo = i;
                            if (i > dHi) dHi = i;
                            if (samples[i].dual) t.partDual = true;
                        }
                    }
                    if (dLo <= dHi) {
                        t.s0 = std::max(fullS0, dLo - 1);
                        t.s1 = std::min(fullS1, dHi + 1);
                        t.hasSamples = true;
                    }
                }

                tiles.push_back(t);
                float const advance = std::max(fixedWorldW * 0.35f, nextX - curX);
                curX += advance;
                if (tiles.size() >= 2000) break;  // safety cap
            }
        } else {
            // Single panoramic image covering [fullXMin, fullXMax]
            Tile t;
            t.xMin = fullXMin;
            t.xMax = fullXMax;
            t.s0 = fullS0;
            t.s1 = fullS1;
            t.hasSamples = !samples.empty();
            t.partDual = everDual;

            float yMin = 1e9f, yMax = -1e9f;
            if (t.hasSamples) {
                for (int i = fullS0; i <= fullS1; ++i) {
                    yMin = std::min(yMin, samples[i].y1);
                    yMax = std::max(yMax, samples[i].y1);
                    if (samples[i].dual) {
                        yMin = std::min(yMin, samples[i].y2);
                        yMax = std::max(yMax, samples[i].y2);
                    }
                }
                yMin = std::max(0.f, yMin - 130.f);
                yMax = yMax + 150.f;
            } else {
                for (ObjSnap const& s : staticSnaps) {
                    if (s.rect.maxX() < fullXMin || s.rect.x > fullXMax) continue;
                    yMin = std::min(yMin, s.rect.y);
                    yMax = std::max(yMax, s.rect.y + s.rect.h);
                }
                if (yMin > yMax) { yMin = 0.f; yMax = 360.f; }
                else { yMin = std::max(0.f, yMin - 90.f); yMax += 110.f; }
            }
            t.yMin = yMin;
            t.yMax = yMax;

            float const spanX = std::max(120.f, t.xMax - t.xMin);
            float const spanY = std::max(180.f, t.yMax - t.yMin);
            t.topBand = opt.showHud ? (t.partDual ? 70 : 46) : 0;
            t.botBand = opt.showHud ? 28 : 0;

            float scale = 1.f;
            if (opt.pxPerCoord > 0.0) {
                scale = static_cast<float>(opt.pxPerCoord * opt.zoom);
            } else if (opt.pxPerBlock > 0.0) {
                scale = static_cast<float>((opt.pxPerBlock / 30.0) * opt.zoom);
            } else if (opt.width > 0) {
                scale = static_cast<float>(opt.width) / spanX;
            } else {
                scale = static_cast<float>(1.0 * opt.zoom);
                constexpr float kAutoMaxWidth = 24000.f;
                if (spanX * scale > kAutoMaxWidth) scale = kAutoMaxWidth / spanX;
                if (opt.height > 0 && opt.height > t.topBand + t.botBand + 40)
                    scale = std::min(scale, static_cast<float>(opt.height - t.topBand - t.botBand) / spanY);
            }
            t.scale = scale;
            t.imgW = std::max(320, (!explicitDensity && opt.width > 0) ? opt.width : static_cast<int>(std::ceil(spanX * scale)));
            t.gameH = std::max(140, (!explicitDensity && opt.height > t.topBand + t.botBand + 40)
                                        ? (opt.height - t.topBand - t.botBand)
                                        : static_cast<int>(std::ceil(spanY * scale)));
            tiles.push_back(t);
        }

        auto makeSlicePath = [&](size_t partIdx, size_t totalParts) -> std::string {
            if (totalParts <= 1) return opt.imagePath;
            int const digits = totalParts >= 100 ? 3 : 2;
            char suf[32];
            std::snprintf(suf, sizeof suf, "_%0*zu", digits, partIdx + 1);
            size_t const dot = opt.imagePath.find_last_of('.');
            size_t const slash = opt.imagePath.find_last_of("/\\");
            if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
                return opt.imagePath.substr(0, dot) + suf + opt.imagePath.substr(dot);
            return opt.imagePath + suf + ".png";
        };

        bool allOk = true;
        for (size_t partIdx = 0; partIdx < tiles.size(); ++partIdx) {
            Tile const& tile = tiles[partIdx];
            float const xMin = tile.xMin;
            float const xMax = tile.xMax;
            float const yMin = tile.yMin;
            float const yMax = tile.yMax;
            float const scale = tile.scale;
            int const imgW = tile.imgW;
            int const gameH = tile.gameH;
            int const topBand = tile.topBand;
            int const botBand = tile.botBand;
            int const imgH = gameH + topBand + botBand;
            int const s0 = tile.s0;
            int const s1 = tile.s1;
            bool const hasPartSamples = tile.hasSamples;
            bool const partDual = tile.partDual;
            float const lineMul = opt.splitImage ? std::max(1.f, static_cast<float>(gameH) / 720.f) : 1.f;

            Canvas cv(imgW, imgH);
            cv.clear({13, 15, 22, 255});

            View v;
            v.x0 = xMin;
            v.y1 = yMax;
            v.scale = scale;
            v.viewY0 = topBand;
            v.viewH = gameH;
            v.w = imgW;
            v.h = imgH;

            // Clip all gameplay elements strictly inside [topBand, topBand + gameH - 1]
            cv.setClipY(topBand, topBand + gameH - 1);

            // Subtle 30-unit world grid in split mode (matches video camera aesthetic)
            if (opt.splitImage) {
                float const gx0 = std::floor(xMin / 30.f) * 30.f;
                for (float gx = gx0; gx <= xMax + 30.f; gx += 30.f) {
                    float const px = v.sx(gx);
                    cv.drawLine(px, static_cast<float>(topBand), px, static_cast<float>(topBand + gameH - 1), {24, 29, 42, 160}, 1.f);
                }
                float const gy0 = std::floor(yMin / 30.f) * 30.f;
                for (float gy = gy0; gy <= yMax + 30.f; gy += 30.f) {
                    float const py = v.sy(gy);
                    cv.drawLine(0.f, py, static_cast<float>(imgW), py, {24, 29, 42, 160}, 1.f);
                }
            }

            // Adaptive % vertical guide lines (1% on tight camera tiles, 5% on wide panoramas)
            int pctStep = 5;
            if (w.length > 0.f) {
                double const pctSpan = 100.0 * static_cast<double>(xMax - xMin) / static_cast<double>(w.length);
                if (pctSpan <= 10.0) pctStep = 1;
                else if (pctSpan <= 25.0) pctStep = 2;
                for (int pct = 0; pct <= 100; pct += pctStep) {
                    float const gx = static_cast<float>(pct) * 0.01f * w.length;
                    if (gx < xMin || gx > xMax) continue;
                    int const px = static_cast<int>(std::lround(v.sx(gx)));
                    cv.drawLine(static_cast<float>(px), static_cast<float>(topBand), static_cast<float>(px),
                                static_cast<float>(topBand + gameH - 1), {48, 56, 78, 130}, 1.f);
                }
            }
            if (yMin <= 5.f) {
                float const gy = v.sy(0.f);
                cv.drawLine(0.f, gy, static_cast<float>(imgW), gy, {90, 110, 150, 195}, 2.f * lineMul);
            }

            if (opt.showObjects) {
                for (ObjSnap const& snap : staticSnaps) drawObjSnap(cv, v, snap, false, lineMul);
                for (ObjSnap const& snap : dynBestSnap) drawObjSnap(cv, v, snap, opt.showMovingGhosts, lineMul);
            }

            // Draw ghost hitboxes at requested frame/tick frequency (min 1, default 80)
            if (opt.showHitboxes && hasPartSamples) {
                int const step = std::max(1, opt.ghostFreq);
                uint8_t const stampAlpha = step <= 2 ? 75 : (step <= 8 ? 115 : (step <= 24 ? 160 : 210));
                bool const useFast = step <= 12;
                for (int i = s0; i <= s1; ++i) {
                    bool const isEnd = (i == s0 || i == s1);
                    if (!isEnd && ((i - fullS0) % step) != 0) continue;
                    auto const& sp = samples[i];
                    if (isEnd || !useFast) {
                        bool const sameSpot = sp.dual && std::hypot(sp.p1.x - sp.p2.x, sp.p1.y - sp.p2.y) < 12.f;
                        char const* t1 = (isEnd || step >= 60) ? (sameSpot ? "P1+P2" : (sp.dual ? "P1" : nullptr)) : nullptr;
                        float const aScale = isEnd ? 1.f : (stampAlpha / 255.f);
                        float const pThick = static_cast<float>(std::max(0.5, opt.playerHitboxThickness));
                        drawPlayer3Hitboxes(cv, v, sp.p1, t1, aScale, lineMul, pThick);
                        if (sp.dual && !sameSpot)
                            drawPlayer3Hitboxes(cv, v, sp.p2, (isEnd || step >= 60) ? "P2" : nullptr, aScale, lineMul, pThick);
                    } else {
                        drawHitboxStampFast(cv, v, makeStamp(sp.tick, sp.p1), stampAlpha);
                        if (sp.dual) drawHitboxStampFast(cv, v, makeStamp(sp.tick, sp.p2), stampAlpha);
                    }
                }
            }

            // Draw path trails on top of ghost hitboxes (bright & thicker while HELD, dimmer & thinner while RELEASED)
            if (opt.showTrail && hasPartSamples) {
                auto holdOf = [&](int i, bool p2) -> bool {
                    uint8_t const b = samples[i].btn;
                    if (p2 && w.twoPlayer) return (b & 2u) != 0;
                    return (b & 1u) != 0;
                };
                auto drawTrail = [&](bool p2) {
                    Color const heldCol = p2 ? Color{56, 238, 255, 250} : Color{46, 250, 128, 250};
                    Color const relCol  = p2 ? Color{68, 128, 165, 195} : Color{72, 138, 108, 195};
                    float const heldW = opt.splitImage ? (2.4f * lineMul) : std::max(2.0f, std::min(3.2f, scale * 1.45f));
                    float const relW  = opt.splitImage ? (1.5f * lineMul) : std::max(1.2f, std::min(2.0f, scale * 0.85f));
                    float lx = -1e9f, ly = -1e9f;
                    bool active = false;
                    bool prevHeld = false;
                    for (int i = s0; i <= s1; ++i) {
                        auto const& sp = samples[i];
                        if (p2 && !sp.dual) { active = false; continue; }
                        float const px = v.sx(p2 ? sp.x2 : sp.x1);
                        float const py = v.sy(p2 ? sp.y2 : sp.y1);
                        bool const curHeld = holdOf(i, p2);
                        if (active) {
                            bool const stateChanged = (curHeld != prevHeld);
                            if (stateChanged || std::hypot(px - lx, py - ly) >= 0.7f || i == s1) {
                                cv.drawLine(lx, ly, px, py, prevHeld ? heldCol : relCol, prevHeld ? heldW : relW);
                                lx = px;
                                ly = py;
                                prevHeld = curHeld;
                            }
                        } else {
                            lx = px;
                            ly = py;
                            prevHeld = curHeld;
                            active = true;
                        }
                    }
                };
                drawTrail(false);
                if (partDual) drawTrail(true);
            }

            // Draw crisp click (▲), release (▼), and swift (◆ + SW:SEQ) markers on the trajectory!
            if (opt.showInputs && hasPartSamples) {
                float const mSz = opt.splitImage ? std::max(0.95f, lineMul * 1.05f) : std::clamp(scale * 0.85f, 0.78f, 1.45f);
                auto drawInputMarkers = [&](bool p2) {
                    bool prevHeld = false;
                    if (s0 > 0) {
                        uint8_t const pb = samples[s0 - 1].btn;
                        prevHeld = (p2 && w.twoPlayer) ? ((pb & 2u) != 0) : ((pb & 1u) != 0);
                    }
                    float lastSwiftLabelX = -1e9f;
                    int swiftStagger = 0;
                    struct SwDraw { float x, y; std::string seq; };
                    std::vector<SwDraw> swifts;
                    for (int i = s0; i <= s1; ++i) {
                        auto const& sp = samples[i];
                        if (p2 && !sp.dual) { prevHeld = false; continue; }
                        uint8_t const b = sp.btn;
                        bool const curHeld = (p2 && w.twoPlayer) ? ((b & 2u) != 0) : ((b & 1u) != 0);
                        sim::SwiftSeq const* sw = sim::swiftOf(b);
                        std::string_view swSeq;
                        if (sw) swSeq = (p2 && w.twoPlayer) ? std::string_view(sw->p2) : std::string_view(sw->p1);
                        bool const sameSpot = p2 && !w.twoPlayer && std::hypot(sp.x1 - sp.x2, sp.y1 - sp.y2) < 12.f;
                        float const px = v.sx(p2 ? sp.x2 : sp.x1);
                        float const py = v.sy(p2 ? sp.y2 : sp.y1);
                        if (!swSeq.empty()) {
                            if (!sameSpot) swifts.push_back({px, py, std::string(swSeq)});
                        } else if (curHeld != prevHeld) {
                            if (!sameSpot) drawClickMarker(cv, px, py, curHeld, p2, mSz);
                        }
                        prevHeld = curHeld;
                    }
                    for (auto const& sw : swifts) {
                        if (sw.x - lastSwiftLabelX < 46.f * mSz) swiftStagger = (swiftStagger + 1) % 3;
                        else swiftStagger = 0;
                        lastSwiftLabelX = sw.x;
                        float const dir = p2 ? 1.f : -1.f;
                        drawSwiftMarker(cv, sw.x, sw.y, sw.seq, p2, mSz, 1.f, -1.f, dir * static_cast<float>(swiftStagger) * 13.f * mSz);
                    }
                };
                drawInputMarkers(false);
                if (partDual) drawInputMarkers(true);
            }

            // Dedicated top & bottom HUD bands (completely outside gameplay!)
            if (opt.showHud) {
                cv.resetClip();
                int const hudS = opt.splitImage ? std::max(1, topBand / (partDual ? 50 : 36)) : 1;
                cv.fillRect(0, 0, imgW - 1, topBand - 1, {12, 16, 24, 255});
                cv.fillRect(0, topBand - std::max(1, hudS), imgW - 1, topBand - 1, {70, 88, 124, 255});

                int const rulerY = 2 * hudS;
                if (w.length > 0.f) {
                    for (int pct = 0; pct <= 100; pct += pctStep) {
                        float const gx = static_cast<float>(pct) * 0.01f * w.length;
                        if (gx < xMin || gx > xMax) continue;
                        int const px = static_cast<int>(std::lround(v.sx(gx)));
                        char buf[16];
                        std::snprintf(buf, sizeof buf, "%d%%", pct);
                        cv.drawText(px + 3 * hudS, rulerY, buf, {195, 210, 235, 255}, hudS, false);
                    }
                }
                if (hasPartSamples) {
                    int const stripH = partDual && opt.splitImage ? std::max(10 * hudS, (topBand - 11 * hudS) / 2 - 6 * hudS) : (13 * hudS);
                    int const barH = std::max(4, 5 * hudS);
                    auto drawModeStrip = [&](bool p2, int y0) {
                        int segStart = s0;
                        auto keyAt = [&](int i) -> uint16_t {
                            if (p2) return samples[i].dual ? samples[i].modeKey2 : 0xFFFFu;
                            return samples[i].modeKey1;
                        };
                        for (int i = s0 + 1; i <= s1 + 1; ++i) {
                            bool const endSeg = (i > s1) || (keyAt(i) != keyAt(segStart));
                            if (!endSeg) continue;
                            uint16_t const mk = keyAt(segStart);
                            if (mk != 0xFFFFu) {
                                auto const& sp = samples[segStart];
                                sim::Player const& pl = p2 ? sp.p2 : sp.p1;
                                ModeInfo const mi = modeInfoOf(pl);
                                int const rx0 = std::max(0, static_cast<int>(std::lround(v.sx(p2 ? sp.x2 : sp.x1))));
                                int const rx1 = std::min(imgW - 1, static_cast<int>(std::lround(v.sx(p2 ? samples[i - 1].x2 : samples[i - 1].x1))));
                                if (rx1 > rx0 + 1) {
                                    cv.fillRect(rx0, y0, rx1, y0 + stripH, {mi.color.r, mi.color.g, mi.color.b, 55});
                                    cv.strokeRect(rx0, y0, rx1, y0 + stripH, {mi.color.r, mi.color.g, mi.color.b, 185}, 1);
                                    std::string tag = std::string(p2 ? "P2:" : (partDual ? "P1:" : "")) + mi.name;
                                    if (pl.vehicleSize < 1.f) tag += " MINI";
                                    if (pl.isUpsideDown) tag += " G+";
                                    int const ty = y0 + std::max(1, (stripH - 7 * hudS) / 2);
                                    if (rx1 - rx0 >= cv.measureText(tag, hudS) + 8 * hudS) {
                                        cv.drawText(rx0 + 4 * hudS, ty, tag, mi.color, hudS, true);
                                    } else if (rx1 - rx0 >= cv.measureText(mi.shortName, hudS) + 4 * hudS) {
                                        cv.drawText(rx0 + 2 * hudS, ty, mi.shortName, mi.color, hudS, true);
                                    }
                                }
                            }
                            segStart = i;
                        }
                        // X-aligned oscilloscope input hold + swift timeline directly beneath the mode strip
                        if (opt.showInputs) {
                            int const iy0 = y0 + stripH + 1;
                            int const iy1 = std::min(topBand - std::max(1, hudS) - 1, iy0 + barH);
                            if (iy1 > iy0) {
                                cv.fillRect(0, iy0, imgW - 1, iy1, {18, 22, 32, 255});
                                Color const holdBar = p2 ? Color{56, 228, 255, 225} : Color{46, 240, 125, 225};
                                bool prevH = false;
                                int holdStartX = 0;
                                for (int i = s0; i <= s1; ++i) {
                                    auto const& sp = samples[i];
                                    bool const active = !p2 || sp.dual;
                                    uint8_t const b = sp.btn;
                                    bool const h = active && ((p2 && w.twoPlayer) ? ((b & 2u) != 0) : ((b & 1u) != 0));
                                    int const px = static_cast<int>(std::lround(v.sx(p2 ? sp.x2 : sp.x1)));
                                    if (h && !prevH) {
                                        holdStartX = px;
                                    } else if (!h && prevH) {
                                        cv.fillRect(holdStartX, iy0 + 1, std::max(holdStartX, px), iy1 - 1, holdBar);
                                        cv.fillRect(px, iy0, px, iy1, {255, 145, 45, 235});
                                    }
                                    if (h && i == s1) cv.fillRect(holdStartX, iy0 + 1, std::max(holdStartX, px), iy1 - 1, holdBar);
                                    prevH = h;
                                }
                                for (int i = s0; i <= s1; ++i) {
                                    auto const& sp = samples[i];
                                    if (p2 && !sp.dual) continue;
                                    sim::SwiftSeq const* sw = sim::swiftOf(sp.btn);
                                    if (!sw) continue;
                                    std::string_view const seq = (p2 && w.twoPlayer) ? std::string_view(sw->p2) : std::string_view(sw->p1);
                                    if (seq.empty()) continue;
                                    int const px = static_cast<int>(std::lround(v.sx(p2 ? sp.x2 : sp.x1)));
                                    cv.fillRect(px - hudS, iy0, px + hudS, iy1, {255, 65, 235, 255});
                                }
                            }
                        }
                    };
                    int const strip1Y = rulerY + 9 * hudS;
                    drawModeStrip(false, strip1Y);
                    if (partDual) drawModeStrip(true, strip1Y + stripH + barH + 3 * hudS);
                }

                // Dedicated bottom bar: info + visual legend + progress bar with 4-decimal % range!
                int const by = topBand + gameH;
                int const bs = opt.splitImage ? std::max(1, botBand / 21) : 1;
                cv.fillRect(0, by, imgW - 1, imgH - 1, {12, 16, 24, 255});
                cv.fillRect(0, by, imgW - 1, by + std::max(1, bs) - 1, {70, 88, 124, 255});
                double const p0 = w.length > 0.f ? std::clamp(100.0 * xMin / w.length, 0.0, 100.0) : 0.0;
                double const p1 = w.length > 0.f ? std::clamp(100.0 * xMax / w.length, 0.0, 100.0) : 100.0;
                char hdr[200];
                int const gf = std::max(1, opt.ghostFreq);
                if (tiles.size() > 1) {
                    std::snprintf(hdr, sizeof hdr, "%s [%zu/%zu] %.0f TPS  GHOST 1/%d%s",
                                  w.levelName.empty() ? "LEVEL" : w.levelName.c_str(), partIdx + 1, tiles.size(),
                                  w.tps, gf, endedDead ? " [DEAD]" : (plan.empty() ? " [MAP ONLY]" : ""));
                } else {
                    std::snprintf(hdr, sizeof hdr, "%s (%.0f TPS, %.1f PPB, GHOST 1/%d)%s",
                                  w.levelName.empty() ? "LEVEL" : w.levelName.c_str(), w.tps, scale * 30.f, gf,
                                  endedDead ? " [DEAD]" : (plan.empty() ? " [MAP ONLY]" : ""));
                }
                char rangeBuf[64];
                std::snprintf(rangeBuf, sizeof rangeBuf, "%.4f%% - %.4f%%", p0, p1);
                int const bty = by + (botBand - 7 * bs) / 2;
                float const bcy = by + botBand * 0.5f;
                int const pbarW = 120 * bs;
                int const pbarH = std::max(7, 7 * bs);
                int const pbarY = by + (botBand - pbarH) / 2;
                auto drawRangeProgressBar = [&](int bx0) -> int {
                    cv.fillRect(bx0, pbarY, bx0 + pbarW, pbarY + pbarH, {20, 26, 40, 255});
                    int const fx0 = static_cast<int>(std::lround(pbarW * (p0 / 100.0)));
                    int const fx1 = std::max(fx0 + std::max(2, bs), static_cast<int>(std::lround(pbarW * (p1 / 100.0))));
                    Color const barCol = endedDead ? Color{255, 72, 82, 255} : Color{46, 235, 125, 255};
                    if (fx0 > 0) cv.fillRect(bx0 + 1, pbarY + 1, bx0 + std::min(pbarW - 1, fx0), pbarY + pbarH - 1, {34, 78, 62, 220});
                    cv.fillRect(bx0 + std::clamp(fx0, 1, pbarW - 1), pbarY + 1,
                                bx0 + std::clamp(fx1, 1, pbarW - 1), pbarY + pbarH - 1, barCol);
                    cv.strokeRect(bx0, pbarY, bx0 + pbarW, pbarY + pbarH, {105, 125, 160, 230}, 1);
                    int const tx = bx0 + pbarW + 6 * bs;
                    cv.drawText(tx, bty, rangeBuf, {240, 246, 255, 255}, bs, false);
                    return pbarW + 6 * bs + cv.measureText(rangeBuf, bs);
                };
                auto drawBottomLegendBlock = [&](int startX, bool includeBar) -> int {
                    int cx = startX;
                    cv.drawText(cx, bty, hdr, {225, 236, 252, 255}, bs, false);
                    cx += cv.measureText(hdr, bs) + 10 * bs;
                    if (includeBar) {
                        cx += drawRangeProgressBar(cx) + 10 * bs;
                    }
                    cv.drawText(cx, bty, "|", {95, 112, 145, 255}, bs, false);
                    cx += 9 * bs;
                    auto swatch = [&](Color col, char const* name, Color txtCol) {
                        cv.fillRect(cx, bty, cx + 7 * bs, bty + 7 * bs, col);
                        cx += 10 * bs;
                        cv.drawText(cx, bty, name, txtCol, bs, false);
                        cx += cv.measureText(name, bs) + 8 * bs;
                    };
                    swatch({255, 58, 78, 255}, "HAZ", {255, 150, 160, 255});
                    swatch({255, 198, 48, 255}, "ROT", {255, 224, 135, 255});
                    swatch({88, 224, 255, 255}, "SOL", {160, 235, 255, 255});
                    if (opt.showInputs) {
                        cv.drawText(cx, bty, "|", {95, 112, 145, 255}, bs, false);
                        cx += 9 * bs;
                        float const isz = static_cast<float>(bs) * 0.85f;
                        drawClickMarker(cv, static_cast<float>(cx + 4 * bs), bcy + 1.8f * isz, true, false, isz);
                        cx += 10 * bs;
                        cv.drawText(cx, bty, "CLICK", {115, 255, 165, 255}, bs, false);
                        cx += cv.measureText("CLICK", bs) + 8 * bs;
                        drawClickMarker(cv, static_cast<float>(cx + 4 * bs), bcy - 1.8f * isz, false, false, isz);
                        cx += 10 * bs;
                        cv.drawText(cx, bty, "REL", {255, 185, 110, 255}, bs, false);
                        cx += cv.measureText("REL", bs) + 8 * bs;
                        drawSwiftMarker(cv, static_cast<float>(cx + 5 * bs), bcy, "", false, isz * 0.72f);
                        cx += 12 * bs;
                        cv.drawText(cx, bty, "SWIFT", {255, 150, 250, 255}, bs, false);
                        cx += cv.measureText("SWIFT", bs) + 10 * bs;
                    }
                    return cx - startX;
                };
                if (opt.splitImage) {
                    int const leftW = drawBottomLegendBlock(10 * bs, false);
                    int const barGroupW = pbarW + 6 * bs + cv.measureText(rangeBuf, bs);
                    int const barX = imgW - 10 * bs - barGroupW;
                    if (barX > 10 * bs + leftW + 8 * bs) drawRangeProgressBar(barX);
                    else {
                        int const rw = cv.measureText(rangeBuf, bs);
                        if (imgW - 10 * bs - rw > 10 * bs + leftW)
                            cv.drawText(imgW - 10 * bs - rw, bty, rangeBuf, {240, 246, 255, 255}, bs, false);
                    }
                } else {
                    int const blockW = drawBottomLegendBlock(10 * bs, true);
                    int const repeatStep = std::max(1600, blockW + 240);
                    for (int rx = 10 + repeatStep; rx + blockW < imgW - 20; rx += repeatStep)
                        drawBottomLegendBlock(rx, true);
                }
            }

            std::string const outPath = makeSlicePath(partIdx, tiles.size());
            bool const ok = writePng(outPath, cv);
            if (ok) {
                if (tiles.size() > 1) {
                    double const p0 = w.length > 0.f ? std::clamp(100.0 * xMin / w.length, 0.0, 100.0) : 0.0;
                    double const p1 = w.length > 0.f ? std::clamp(100.0 * xMax / w.length, 0.0, 100.0) : 100.0;
                    std::printf("render image [%zu/%zu]: %s (%dx%d, gameplay %dx%d, x=%.0f..%.0f [%.1f%%..%.1f%%], y=%.0f..%.0f)\n",
                                partIdx + 1, tiles.size(), outPath.c_str(), imgW, imgH, imgW, gameH,
                                xMin, xMax, p0, p1, yMin, yMax);
                } else {
                    std::printf("render image : %s (%dx%d, gameplay %dx%d, ppb=%.1f [%.2f px/unit], x=%.0f..%.0f, y=%.0f..%.0f)\n",
                                outPath.c_str(), imgW, imgH, imgW, gameH, scale * 30.f, scale, xMin, xMax, yMin, yMax);
                }
            } else {
                std::fprintf(stderr, "render image : failed to write %s\n", outPath.c_str());
                allOk = false;
            }
        }
        return allOk;
    }

    // Renders a side-scrolling hitbox video:
    //   - Gameplay viewport is exact 16:9 (e.g. 1280x720, 1920x1080, 2560x1440, 3840x2160, 7680x4320)
    //   - When HUD is on, output stretches vertically to 16:10 (e.g. 1280x800, 1920x1200, 3840x2400) so NO UI overlaps gameplay!
    //   - Supports persistent hitbox trail stamped every `hitboxTrailFreq` ticks (default 1)!
    inline bool renderVideo(sim::Game const& start, std::vector<uint8_t> const& plan, RenderOptions const& opt) {
        using namespace detail;
        if (!start.world || opt.videoPath.empty()) return false;
        sim::World const& w = *start.world;
        double const tps = w.tps > 0.0 ? w.tps : 240.0;
        int const fps = std::clamp(opt.fps, 10, 240);

        // Compute 16:9 gameplay dimensions + 16:10 total frame when HUD is enabled
        int const gameH = ((opt.height > 0 ? opt.height : std::max(240, opt.resolution)) & ~1);
        int const vidW = ((opt.width > 0 ? opt.width : ((gameH * 16) / 9)) & ~1);
        int topH = 0, botH = 0;
        int vidH = gameH;
        if (opt.showHud) {
            int const total1610 = ((vidW * 10) / 16) & ~1;
            int const extraH = std::max(64, total1610 - gameH) & ~1;
            topH = ((extraH * 65) / 100) & ~1;
            botH = extraH - topH;
            vidH = gameH + topH + botH;
        }
        float const resScale = std::max(1.f, static_cast<float>(gameH) / 720.f);
        double const playSpeed = opt.speed > 0.01 ? opt.speed : 1.0;
        int const trailFreq = std::max(1, opt.hitboxTrailFreq);

        // Quick pre-pass for range resolution, trail polyline, click/release and swift markers
        std::vector<float> allX1, allY1, allX2, allY2;
        std::vector<uint8_t> allDual;
        std::vector<uint8_t> allBtn;
        struct VideoClick {
            int tick = 0;
            float x = 0.f, y = 0.f;
            bool press = false;
            bool p2 = false;
        };
        struct VideoSwift {
            int tick = 0;
            float x = 0.f, y = 0.f;
            bool p2 = false;
            std::string seq;
        };
        std::vector<VideoClick> videoClicks;
        std::vector<VideoSwift> videoSwifts;
        {
            sim::Game g = start;
            size_t const maxT = plan.empty() ? static_cast<size_t>(std::lround(tps * 10.0)) : plan.size();
            allX1.reserve(maxT + 1);
            allY1.reserve(maxT + 1);
            allX2.reserve(maxT + 1);
            allY2.reserve(maxT + 1);
            allDual.reserve(maxT + 1);
            allBtn.reserve(maxT + 1);
            bool prevH1 = false, prevH2 = false;
            for (size_t t = 0; t <= maxT; ++t) {
                uint8_t const b = t < plan.size() ? plan[t] : 0;
                allX1.push_back(g.p1.x);
                allY1.push_back(g.p1.y);
                allX2.push_back(g.p2.x);
                allY2.push_back(g.p2.y);
                allDual.push_back(g.isDualMode ? 1 : 0);
                allBtn.push_back(b);

                bool const h1 = (b & 1u) != 0;
                bool const h2 = w.twoPlayer ? ((b & 2u) != 0) : h1;
                sim::SwiftSeq const* sw = sim::swiftOf(b);
                if (sw && !sw->p1.empty()) {
                    videoSwifts.push_back({static_cast<int>(t), g.p1.x, g.p1.y, false, swiftTag(sw->p1)});
                } else if (h1 != prevH1) {
                    videoClicks.push_back({static_cast<int>(t), g.p1.x, g.p1.y, h1, false});
                }
                if (g.isDualMode) {
                    bool const sameSpot = !w.twoPlayer && std::hypot(g.p1.x - g.p2.x, g.p1.y - g.p2.y) < 12.f;
                    std::string_view const sw2 = sw ? (w.twoPlayer ? std::string_view(sw->p2) : std::string_view(sw->p1)) : std::string_view{};
                    if (!sameSpot) {
                        if (!sw2.empty()) {
                            videoSwifts.push_back({static_cast<int>(t), g.p2.x, g.p2.y, true, swiftTag(sw2)});
                        } else if (h2 != prevH2) {
                            videoClicks.push_back({static_cast<int>(t), g.p2.x, g.p2.y, h2, true});
                        }
                    }
                }
                prevH1 = h1;
                prevH2 = g.isDualMode ? h2 : false;

                if (g.died || g.completed || t == maxT) break;
                opt.seed.beforeTick(g);
                sim::stepTick(g, b);
            }
        }
        int startTick = 0, endTick = 0;
        resolveRange(allX1, w.length, opt, startTick, endTick);
        if (endTick <= startTick) {
            std::fprintf(stderr, "render video : empty tick range [%d, %d]\n", startTick, endTick);
            return false;
        }

        auto endsWith = [](std::string const& s, char const* suf) {
            size_t const l = std::strlen(suf);
            return s.size() >= l && s.compare(s.size() - l, l, suf) == 0;
        };
        std::string codecArgs = "-c:v libx264 -pix_fmt yuv420p -crf 20 -preset fast -movflags +faststart";
        if (endsWith(opt.videoPath, ".webm"))
            codecArgs = "-c:v libvpx-vp9 -crf 30 -b:v 0 -pix_fmt yuv420p";
        else if (endsWith(opt.videoPath, ".gif"))
            codecArgs = "-vf split[s0][s1];[s0]palettegen[p];[s1][p]paletteuse";

        std::string quoted = "'";
        for (char c : opt.videoPath) {
            if (c == '\'') quoted += "'\\''";
            else quoted += c;
        }
        quoted += "'";

        char cmd[1024];
        std::snprintf(cmd, sizeof cmd,
                      "ffmpeg -y -loglevel error -f rawvideo -pix_fmt rgb24 -s %dx%d -r %d -i - %s %s",
                      vidW, vidH, fps, codecArgs.c_str(), quoted.c_str());
#ifdef _WIN32
        std::FILE* pipe = _popen(cmd, "wb");
#else
        std::FILE* pipe = popen(cmd, "w");
#endif
        if (!pipe) {
            std::fprintf(stderr, "render video : failed to launch ffmpeg (is ffmpeg in PATH?)\n");
            return false;
        }

        std::vector<int> renderObjs;
        renderObjs.reserve(w.objs.size());
        for (size_t i = 0; i < w.objs.size(); ++i)
            if (isRenderableObject(w.objs[i])) renderObjs.push_back(static_cast<int>(i));

        // Persistent hitbox trail buffer (pre-populated slightly before startTick so frame 1 already shows trailing hitboxes!)
        std::vector<HitboxStamp> trailP1;
        std::vector<HitboxStamp> trailP2;
        int const stampFromTick = std::max(0, startTick - static_cast<int>(tps * 2.5));
        bool const useTimeTrail = (opt.hitboxTrailInterval > 0.0);
        double nextTrailTime = std::floor((static_cast<double>(stampFromTick) / tps) / std::max(1e-6, opt.hitboxTrailInterval)) * opt.hitboxTrailInterval;
        if (!useTimeTrail) nextTrailTime = 0.0;
        auto recordStampIfDue = [&](int t, sim::Game const& gs) {
            if (!opt.showHitboxes || !opt.hitboxTrail || t < stampFromTick) return;
            if (useTimeTrail) {
                double const curTime = static_cast<double>(t) / tps;
                if (curTime + 1e-9 < nextTrailTime) return;
                while (nextTrailTime <= curTime + 1e-9) nextTrailTime += opt.hitboxTrailInterval;
            } else {
                if ((t % trailFreq) != 0) return;
            }
            trailP1.push_back(makeStamp(t, gs.p1));
            if (gs.isDualMode) trailP2.push_back(makeStamp(t, gs.p2));
        };

        // Track swift clicks and sub-frame taps across EVERY simulated tick so 60fps video never misses a 1-tick input!
        int lastSwiftTick[2] = {-1000000, -1000000};
        std::string lastSwiftSeq[2];
        int const swiftHudPersistTicks = std::max(1, static_cast<int>(std::lround(tps * 0.25)));
        int const swiftPulseTicks = std::max(1, static_cast<int>(std::lround(tps * 0.35)));
        auto noteInputTick = [&](int t, uint8_t b, bool dual, bool& tap1, bool& tap2) {
            if (b & 1u) tap1 = true;
            if (w.twoPlayer ? ((b & 2u) != 0) : ((b & 1u) != 0)) tap2 = true;
            if (sim::SwiftSeq const* sw = sim::swiftOf(b)) {
                if (!sw->p1.empty()) {
                    lastSwiftTick[0] = t;
                    lastSwiftSeq[0] = swiftTag(sw->p1);
                    if (!w.twoPlayer && dual) {
                        lastSwiftTick[1] = t;
                        lastSwiftSeq[1] = lastSwiftSeq[0];
                    }
                }
                if (w.twoPlayer && !sw->p2.empty()) {
                    lastSwiftTick[1] = t;
                    lastSwiftSeq[1] = swiftTag(sw->p2);
                }
            }
        };

        sim::Game g = start;
        bool dummyTap1 = false, dummyTap2 = false;
        for (int t = 0; t < startTick && !g.died && !g.completed; ++t) {
            uint8_t const b = t < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(t)] : 0;
            noteInputTick(t, b, g.isDualMode, dummyTap1, dummyTap2);
            recordStampIfDue(t, g);
            opt.seed.beforeTick(g);
            sim::stepTick(g, b);
        }
        recordStampIfDue(startTick, g);

        float camY = g.p1.y;
        float camZoom = g.cameraZoom > 0.1f ? g.cameraZoom : 1.f;
        double const ticksPerFrame = (tps * playSpeed) / static_cast<double>(fps);
        int curTick = startTick;
        Canvas cv(vidW, vidH);

        int framesWritten = 0;
        double nextTickD = static_cast<double>(startTick);
        int const tailHoldFrames = (endTick == static_cast<int>(allX1.size()) - 1) ? static_cast<int>(fps * 0.6) : 0;
        uint8_t const trailAlpha = useTimeTrail ? 145 : (trailFreq == 1 ? 58 : (trailFreq <= 4 ? 95 : (trailFreq <= 12 ? 140 : 185)));

        auto renderOneFrame = [&](int tickNow, uint8_t btnNow, bool tap1, bool tap2) {
            cv.resetClip();
            cv.clear({13, 15, 22, 255});

            // Gameplay strictly clipped inside [topH, topH + gameH - 1]
            cv.setClipY(topH, topH + gameH - 1);

            float targetY = g.isDualMode ? 0.5f * (g.p1.y + g.p2.y) : g.p1.y;
            if (g.hasModeGround) {
                float const lo = sim::getMinPortalY(g);
                float const hi = sim::getMaxPortalY(g);
                if (hi > lo) targetY = 0.5f * (lo + hi);
            }
            float const targetZoom = (g.cameraZoom > 0.1f ? g.cameraZoom : 1.f);
            camY += (targetY - camY) * 0.18f;
            camZoom += (targetZoom - camZoom) * 0.15f;

            float const baseScale = (static_cast<float>(gameH) / 340.f) * camZoom * static_cast<float>(opt.zoom);
            float const viewWorldW = static_cast<float>(vidW) / baseScale;
            float const viewWorldH = static_cast<float>(gameH) / baseScale;

            View v;
            v.scale = baseScale;
            v.viewY0 = topH;
            v.viewH = gameH;
            v.w = vidW;
            v.h = vidH;
            v.x0 = g.p1.x - viewWorldW * 0.30f;
            v.y1 = camY + viewWorldH * 0.50f;
            if (v.y1 - viewWorldH < -30.f) v.y1 = viewWorldH - 30.f;

            // Subtle 30-unit world grid
            float const gridStartX = std::floor(v.x0 / 30.f) * 30.f;
            for (float gx = gridStartX; gx <= v.x0 + viewWorldW + 30.f; gx += 30.f) {
                float const px = v.sx(gx);
                cv.drawLine(px, static_cast<float>(topH), px, static_cast<float>(topH + gameH - 1), {24, 29, 42, 160}, 1.f);
            }
            float const gridStartY = std::floor((v.y1 - viewWorldH) / 30.f) * 30.f;
            for (float gy = gridStartY; gy <= v.y1 + 30.f; gy += 30.f) {
                float const py = v.sy(gy);
                cv.drawLine(0.f, py, static_cast<float>(vidW), py, {24, 29, 42, 160}, 1.f);
            }
            float const gndY = v.sy(0.f);
            if (gndY >= topH && gndY < topH + gameH)
                cv.drawLine(0.f, gndY, static_cast<float>(vidW), gndY, {100, 125, 175, 220}, 2.f * resScale);

            if (opt.showModeBounds && g.hasModeGround) {
                float const loY = v.sy(sim::getMinPortalY(g));
                float const hiY = v.sy(sim::getMaxPortalY(g));
                if (loY >= topH && loY < topH + gameH)
                    cv.drawDashedLine(0.f, loY, static_cast<float>(vidW), loY, {95, 165, 240, 130}, 1.2f * resScale, 8.f * resScale, 6.f * resScale);
                if (hiY >= topH && hiY < topH + gameH)
                    cv.drawDashedLine(0.f, hiY, static_cast<float>(vidW), hiY, {95, 165, 240, 130}, 1.2f * resScale, 8.f * resScale, 6.f * resScale);
            }

            // Live objects (moving, rotating, scaling, toggled!)
            if (opt.showObjects) {
                float const visMinX = v.x0 - 120.f;
                float const visMaxX = v.x0 + viewWorldW + 120.f;
                for (int idx : renderObjs) {
                    sim::Obj const& o = w.objs[static_cast<size_t>(idx)];
                    if (!o.movable && (o.rect.maxX() < visMinX || o.rect.x > visMaxX)) continue;
                    ObjSnap const snap = snapshotObj(g, idx);
                    drawObjSnap(cv, v, snap, false, resScale);
                }
            }

            // Persistent hitbox trail (keeps stamped player 3-hitboxes drawn behind the player!)
            if (opt.showHitboxes && opt.hitboxTrail) {
                float const minVisX = v.x0 - 45.f;
                float const maxVisX = v.x0 + viewWorldW + 45.f;
                for (HitboxStamp const& st : trailP1) {
                    if (st.x < minVisX || st.x > maxVisX) continue;
                    drawHitboxStampFast(cv, v, st, trailAlpha);
                }
                for (HitboxStamp const& st : trailP2) {
                    if (st.x < minVisX || st.x > maxVisX) continue;
                    drawHitboxStampFast(cv, v, st, trailAlpha);
                }
            }

            // Path centerline ribbon (recent + lookahead, with held vs released intensity)
            int const backTicks = static_cast<int>(tps * 2.0);
            int const fwdTicks = static_cast<int>(tps * 2.5);
            int const tLo = std::max(0, tickNow - backTicks);
            int const tHi = std::min(static_cast<int>(allX1.size()) - 1, tickNow + fwdTicks);
            if (opt.showTrail && !allX1.empty()) {
                auto drawSideTrail = [&](bool p2) {
                    Color const pastHeld = p2 ? Color{56, 238, 255, 245} : Color{46, 250, 128, 245};
                    Color const pastRel  = p2 ? Color{68, 128, 165, 185} : Color{72, 138, 108, 185};
                    Color const futHeld  = p2 ? Color{56, 232, 255, 105} : Color{46, 245, 125, 110};
                    Color const futRel   = p2 ? Color{60, 110, 145, 65}  : Color{60, 115, 90, 65};
                    float lx = 0.f, ly = 0.f;
                    bool have = false;
                    bool prevHeld = false;
                    for (int t = tLo; t <= tHi; ++t) {
                        if (p2 && !allDual[t]) { have = false; continue; }
                        float const px = v.sx(p2 ? allX2[t] : allX1[t]);
                        float const py = v.sy(p2 ? allY2[t] : allY1[t]);
                        uint8_t const b = allBtn[t];
                        bool const curHeld = (p2 && w.twoPlayer) ? ((b & 2u) != 0) : ((b & 1u) != 0);
                        if (have && (curHeld != prevHeld || std::hypot(px - lx, py - ly) >= 0.8f || t == tickNow || t == tHi)) {
                            bool const isPast = (t <= tickNow);
                            Color const col = isPast ? (prevHeld ? pastHeld : pastRel) : (prevHeld ? futHeld : futRel);
                            float const lw = (isPast ? (prevHeld ? 2.4f : 1.5f) : (prevHeld ? 1.5f : 1.0f)) * resScale;
                            cv.drawLine(lx, ly, px, py, col, lw);
                            lx = px;
                            ly = py;
                            prevHeld = curHeld;
                        } else if (!have) {
                            lx = px;
                            ly = py;
                            prevHeld = curHeld;
                            have = true;
                        }
                    }
                };
                drawSideTrail(false);
                if (g.isDualMode) drawSideTrail(true);
            }

            // World-space Click (▲), Release (▼), and Swift (◆ + SW:SEQ + animated pulse!) markers
            if (opt.showInputs) {
                float const mSz = std::max(0.95f, resScale * 1.05f);
                float const visMinX = v.x0 - 30.f;
                float const visMaxX = v.x0 + viewWorldW + 30.f;
                auto itC = std::lower_bound(videoClicks.begin(), videoClicks.end(), tLo,
                                            [](VideoClick const& c, int t) { return c.tick < t; });
                for (; itC != videoClicks.end() && itC->tick <= tHi; ++itC) {
                    if (itC->x < visMinX || itC->x > visMaxX) continue;
                    float const aScale = itC->tick <= tickNow ? 0.95f : 0.45f;
                    drawClickMarker(cv, v.sx(itC->x), v.sy(itC->y), itC->press, itC->p2, mSz * 0.9f, aScale);
                }
                auto itS = std::lower_bound(videoSwifts.begin(), videoSwifts.end(), tLo,
                                            [](VideoSwift const& s, int t) { return s.tick < t; });
                float lastSwLabelX[2] = {-1e9f, -1e9f};
                int swStagger[2] = {0, 0};
                for (; itS != videoSwifts.end() && itS->tick <= tHi; ++itS) {
                    if (itS->x < visMinX || itS->x > visMaxX) continue;
                    int const pIdx = itS->p2 ? 1 : 0;
                    float const sx = v.sx(itS->x);
                    float const sy = v.sy(itS->y);
                    if (sx - lastSwLabelX[pIdx] < 54.f * mSz) swStagger[pIdx] = (swStagger[pIdx] + 1) % 3;
                    else swStagger[pIdx] = 0;
                    lastSwLabelX[pIdx] = sx;
                    float const aScale = itS->tick <= tickNow ? 1.f : 0.62f;
                    float pulse = -1.f;
                    if (itS->tick <= tickNow && tickNow - itS->tick <= swiftPulseTicks)
                        pulse = static_cast<float>(tickNow - itS->tick) / static_cast<float>(swiftPulseTicks);
                    float const dir = itS->p2 ? 1.f : -1.f;
                    drawSwiftMarker(cv, sx, sy, itS->seq, itS->p2, mSz, aScale, pulse,
                                    dir * static_cast<float>(swStagger[pIdx]) * 14.f * mSz);
                }
            }

            // Live 3 player hitboxes on top
            if (opt.showHitboxes) {
                bool const sameSpot = g.isDualMode && std::hypot(g.p1.x - g.p2.x, g.p1.y - g.p2.y) < 12.f;
                float const pThick = static_cast<float>(std::max(0.5, opt.playerHitboxThickness));
                drawPlayer3Hitboxes(cv, v, g.p1, sameSpot ? "P1+P2" : (g.isDualMode ? "P1" : nullptr), 1.f, resScale, pThick);
                if (g.isDualMode && !sameSpot) drawPlayer3Hitboxes(cv, v, g.p2, "P2", 1.f, resScale, pThick);
            }

            // Dedicated top + bottom HUD bars (never overlapping the 16:9 gameplay viewport!)
            if (opt.showHud) {
                std::string_view const sw1 = (tickNow - lastSwiftTick[0] <= swiftHudPersistTicks)
                                                 ? std::string_view(lastSwiftSeq[0]) : std::string_view{};
                std::string_view const sw2 = (tickNow - lastSwiftTick[1] <= swiftHudPersistTicks)
                                                 ? std::string_view(lastSwiftSeq[1]) : std::string_view{};
                drawVideoHudBars(cv, topH, topH + gameH, botH, g, w, tickNow, tps, btnNow, tap1, tap2, sw1, sw2,
                                 opt.showHitboxes, opt.showInputs, opt.hitboxTrail, trailFreq, opt.hitboxTrailInterval);
            }

            std::fwrite(cv.rgb.data(), 1, cv.rgb.size(), pipe);
            ++framesWritten;
        };

        while (true) {
            int const targetTick = std::min(endTick, static_cast<int>(std::lround(nextTickD)));
            bool tap1 = false, tap2 = false;
            while (curTick < targetTick && !g.died && !g.completed) {
                uint8_t const b = curTick < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(curTick)] : 0;
                noteInputTick(curTick, b, g.isDualMode, tap1, tap2);
                opt.seed.beforeTick(g);
                sim::stepTick(g, b);
                ++curTick;
                recordStampIfDue(curTick, g);
            }
            uint8_t const btnNow = curTick < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(curTick)] : 0;
            noteInputTick(curTick, btnNow, g.isDualMode, tap1, tap2);
            renderOneFrame(curTick, btnNow, tap1, tap2);
            if (curTick >= endTick || g.died || g.completed) break;
            nextTickD += ticksPerFrame;
        }
        uint8_t const finalBtn = curTick < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(curTick)] : 0;
        for (int k = 0; k < tailHoldFrames; ++k) renderOneFrame(curTick, finalBtn, false, false);

#ifdef _WIN32
        int const rc = _pclose(pipe);
#else
        int const rc = pclose(pipe);
#endif
        if (rc == 0) {
            std::printf("render video : %s (%dx%d [gameplay %dx%d] @ %d fps, %d frames, %.1f s, ticks %d..%d, hitbox-trail=%s)\n",
                        opt.videoPath.c_str(), vidW, vidH, vidW, gameH, fps, framesWritten,
                        static_cast<double>(framesWritten) / fps, startTick, curTick,
                        opt.hitboxTrail ? ("1/" + std::to_string(trailFreq)).c_str() : "off");
            return true;
        }
        std::fprintf(stderr, "render video : ffmpeg exited with code %d\n", rc);
        return false;
    }

}  // namespace ap::render
