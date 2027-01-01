// Hitbox renderer for apsim CLI: exports whole-level panoramic PNG images and side-scrolling videos (via ffmpeg).
// Uses the exact simulator geometry (circles/saws, rotated OBBs, slopes, moving/toggled objects, 3 player hitboxes).

#pragma once

#include "../sim/gd.hpp"
#include "../sim/object_ids.hpp"
#include "../sim/world.hpp"

#include <algorithm>
#include <array>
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

    struct RenderOptions {
        std::string imagePath;
        std::string videoPath;
        double fromPct = -1.0;  // 0..100 when >= 0
        double toPct = -1.0;
        int fromTick = -1;
        int toTick = -1;
        int width = 0;          // 0 = auto (1280 for video; whole-level scale for image)
        int height = 0;         // 0 = auto (720 for video; Y-fit for image)
        int fps = 60;
        double speed = 1.0;     // video playback speed multiplier
        double zoom = 1.0;      // zoom multiplier (1.0 = default)
        bool showHitboxes = true;
        bool showObjects = true;
        bool showTrail = true;
        bool showHud = true;
        bool showModeBounds = true;
        bool showMovingGhosts = true;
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
                // ' ' (32)
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
                // '!' (33)
                {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04},
                // '"' (34)
                {0x0A, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00},
                // '#' (35)
                {0x0A, 0x1F, 0x0A, 0x0A, 0x1F, 0x0A, 0x00},
                // '$' (36)
                {0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04},
                // '%' (37)
                {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03},
                // '&' (38)
                {0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D},
                // ''' (39)
                {0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00},
                // '(' (40)
                {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02},
                // ')' (41)
                {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
                // '*' (42)
                {0x00, 0x0A, 0x04, 0x1F, 0x04, 0x0A, 0x00},
                // '+' (43)
                {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00},
                // ',' (44)
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x08},
                // '-' (45)
                {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},
                // '.' (46)
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C},
                // '/' (47)
                {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10},
                // '0' (48)
                {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},
                // '1' (49)
                {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
                // '2' (50)
                {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},
                // '3' (51)
                {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
                // '4' (52)
                {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},
                // '5' (53)
                {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
                // '6' (54)
                {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},
                // '7' (55)
                {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
                // '8' (56)
                {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},
                // '9' (57)
                {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
                // ':' (58)
                {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00},
                // ';' (59)
                {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x04, 0x08},
                // '<' (60)
                {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02},
                // '=' (61)
                {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00},
                // '>' (62)
                {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08},
                // '?' (63)
                {0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04},
                // '@' (64)
                {0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E},
                // 'A' (65)
                {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
                // 'B' (66)
                {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},
                // 'C' (67)
                {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},
                // 'D' (68)
                {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C},
                // 'E' (69)
                {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},
                // 'F' (70)
                {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},
                // 'G' (71)
                {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F},
                // 'H' (72)
                {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
                // 'I' (73)
                {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},
                // 'J' (74)
                {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},
                // 'K' (75)
                {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},
                // 'L' (76)
                {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
                // 'M' (77)
                {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},
                // 'N' (78)
                {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},
                // 'O' (79)
                {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
                // 'P' (80)
                {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
                // 'Q' (81)
                {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},
                // 'R' (82)
                {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},
                // 'S' (83)
                {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},
                // 'T' (84)
                {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
                // 'U' (85)
                {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},
                // 'V' (86)
                {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},
                // 'W' (87)
                {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11},
                // 'X' (88)
                {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
                // 'Y' (89)
                {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},
                // 'Z' (90)
                {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},
                // '[' (91)
                {0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E},
                // '\' (92)
                {0x10, 0x08, 0x08, 0x04, 0x02, 0x02, 0x01},
                // ']' (93)
                {0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E},
                // '^' (94)
                {0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00},
                // '_' (95)
                {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F},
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

        // Software RGB24 canvas with alpha-blended anti-aliased primitives
        struct Canvas {
            int w = 0;
            int h = 0;
            std::vector<uint8_t> rgb;

            Canvas() = default;
            Canvas(int width, int height) : w(width), h(height), rgb(static_cast<size_t>(width) * height * 3, 0) {}

            void clear(Color c) {
                for (size_t i = 0; i < rgb.size(); i += 3) {
                    rgb[i] = c.r;
                    rgb[i + 1] = c.g;
                    rgb[i + 2] = c.b;
                }
            }

            inline void blend(int x, int y, Color c, float cov = 1.f) {
                if (x < 0 || x >= w || y < 0 || y >= h) return;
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
                y0 = std::max(0, y0);
                x1 = std::min(w - 1, x1);
                y1 = std::min(h - 1, y1);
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
                fillRect(x0, y0, x1, y0 + t - 1, c);
                fillRect(x0, y1 - t + 1, x1, y1, c);
                fillRect(x0, y0 + t, x0 + t - 1, y1 - t, c);
                fillRect(x1 - t + 1, y0 + t, x1, y1 - t, c);
            }

            void drawLine(float x0, float y0, float x1, float y1, Color c, float thick = 1.5f) {
                float const dx = x1 - x0;
                float const dy = y1 - y0;
                float const len2 = dx * dx + dy * dy;
                float const half = thick * 0.5f;
                int const bx0 = std::max(0, static_cast<int>(std::floor(std::min(x0, x1) - half - 1.5f)));
                int const bx1 = std::min(w - 1, static_cast<int>(std::ceil(std::max(x0, x1) + half + 1.5f)));
                int const by0 = std::max(0, static_cast<int>(std::floor(std::min(y0, y1) - half - 1.5f)));
                int const by1 = std::min(h - 1, static_cast<int>(std::ceil(std::max(y0, y1) + half + 1.5f)));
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
                int const y0 = std::max(0, static_cast<int>(std::floor(cy - r - 1.5f)));
                int const y1 = std::min(h - 1, static_cast<int>(std::ceil(cy + r + 1.5f)));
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
                int const y0 = std::max(0, static_cast<int>(std::floor(cy - r - half - 1.5f)));
                int const y1 = std::min(h - 1, static_cast<int>(std::ceil(cy + r + half + 1.5f)));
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
                int const y0 = std::max(0, static_cast<int>(std::floor(minY)));
                int const y1 = std::min(h - 1, static_cast<int>(std::ceil(maxY)));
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

            // Filter scanlines using PNG Sub filter (filter byte = 1) for strong compression on flat hitbox regions.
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

            // Adler32 over raw filtered stream
            uint32_t s1 = 1, s2 = 0;
            for (uint8_t b : raw) {
                s1 += b;
                if (s1 >= 65521u) s1 -= 65521u;
                s2 += s1;
                if (s2 >= 65521u) s2 -= 65521u;
            }
            uint32_t const adler = (s2 << 16) | s1;

            // Fixed-Huffman DEFLATE with fast 3-byte hash LZ77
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

            putBits(1, 1);  // BFINAL = 1
            putBits(1, 2);  // BTYPE = 01 (fixed Huffman)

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
                    // Also check direct run-length distance 1 or 3 (super common after Sub filter!)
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
                        if (bestLen < kLenBase[k + 1]) {
                            lc = k;
                            break;
                        }
                    emitLitLen(257 + lc);
                    if (kLenExt[lc]) putBits(static_cast<uint32_t>(bestLen - kLenBase[lc]), kLenExt[lc]);
                    int dc = 29;
                    for (int k = 0; k < 29; ++k)
                        if (bestDist < kDistBase[k + 1]) {
                            dc = k;
                            break;
                        }
                    putRevBits(static_cast<uint32_t>(dc), 5);
                    if (kDistExt[dc]) putBits(static_cast<uint32_t>(bestDist - kDistBase[dc]), kDistExt[dc]);
                    // Populate hash for skipped positions (lightweight: up to 8)
                    size_t const stepEnd = std::min(n > 2 ? n - 2 : 0, i + static_cast<size_t>(bestLen));
                    for (size_t j = i + 1; j < stepEnd && j < i + 8; ++j) head[hash3(j)] = static_cast<int>(j);
                    i += static_cast<size_t>(bestLen);
                } else {
                    emitLitLen(raw[i]);
                    ++i;
                }
            }
            emitLitLen(256);  // End of block
            if (bitCnt > 0) zdata.push_back(static_cast<uint8_t>(bitBuf & 0xFFu));
            putBE32(zdata, adler);

            std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            std::vector<uint8_t> ihdr;
            putBE32(ihdr, static_cast<uint32_t>(cv.w));
            putBE32(ihdr, static_cast<uint32_t>(cv.h));
            ihdr.push_back(8);  // 8-bit
            ihdr.push_back(2);  // RGB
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
            float y1 = 0.f;  // world Y at top of canvas (y=0 pixel)
            float scale = 1.f;
            int w = 0;
            int h = 0;

            inline float sx(float wx) const { return (wx - x0) * scale; }
            inline float sy(float wy) const { return (y1 - wy) * scale; }
            inline bool visibleRect(sim::Rect const& r, float margin = 60.f) const {
                float const rx0 = sx(r.x), rx1 = sx(r.x + r.w);
                float const ry0 = sy(r.y + r.h), ry1 = sy(r.y);
                return rx1 >= -margin && rx0 <= w + margin && ry1 >= -margin && ry0 <= h + margin;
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

        inline void drawObjSnap(Canvas& cv, View const& v, ObjSnap const& s, bool showGhost) {
            if (s.disabled) return;
            using namespace sim;
            if (s.radius <= 0.f && !v.visibleRect(s.rect)) return;
            if (s.radius > 0.f) {
                sim::Rect const cr{s.center.x - s.radius, s.center.y - s.radius, s.radius * 2.f, s.radius * 2.f};
                if (!v.visibleRect(cr)) return;
            }

            // Moving object ghost at initial position + dotted vector
            if (showGhost && s.moved) {
                float const x0 = v.sx(s.startCenter.x), y0 = v.sy(s.startCenter.y);
                float const x1 = v.sx(s.center.x), y1 = v.sy(s.center.y);
                cv.drawDashedLine(x0, y0, x1, y1, {160, 175, 210, 90}, 1.f, 4.f, 4.f);
                if (s.radius > 0.f) {
                    cv.strokeCircle(x0, y0, s.radius * v.scale, {180, 90, 95, 65}, 1.f);
                } else {
                    cv.strokeRect(static_cast<int>(std::lround(v.sx(s.startRect.x))),
                                  static_cast<int>(std::lround(v.sy(s.startRect.y + s.startRect.h))),
                                  static_cast<int>(std::lround(v.sx(s.startRect.x + s.startRect.w))),
                                  static_cast<int>(std::lround(v.sy(s.startRect.y))), {150, 165, 200, 55}, 1);
                }
            }

            // 1. Circular hazards / saws (exact circle hitbox!)
            if (s.radius > 0.f && (s.type == Hazard || s.type == AnimatedHazard)) {
                float const cx = v.sx(s.center.x);
                float const cy = v.sy(s.center.y);
                float const r = s.radius * v.scale;
                cv.fillCircle(cx, cy, r, {185, 34, 44, 100});
                cv.strokeCircle(cx, cy, r, {255, 78, 88, 245}, std::max(1.4f, std::min(2.6f, v.scale * 1.0f)));
                if (r >= 9.f) {
                    cv.strokeCircle(cx, cy, r * 0.25f, {255, 130, 135, 120}, 1.f);
                    cv.drawLine(cx - 3.f, cy, cx + 3.f, cy, {255, 150, 155, 140}, 1.f);
                    cv.drawLine(cx, cy - 3.f, cx, cy + 3.f, {255, 150, 155, 140}, 1.f);
                }
                return;
            }

            // 2. Slopes (exact right-triangle orientation!)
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
                cv.strokePoly(poly, 3, edge, 1.2f);
                cv.drawLine(poly[1].first, poly[1].second, poly[2].first, poly[2].second, hyp, 1.8f);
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
                    cv.strokePoly(poly, 4, edge, 1.3f);
                } else {
                    int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                    int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                    int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                    int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                    cv.fillRect(x0, y0, x1, y1, fill);
                    cv.strokeRect(x0, y0, x1, y1, edge, 1);
                    if (s.type == Breakable) {
                        cv.drawLine(static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(x1), static_cast<float>(y1), {150, 175, 220, 150}, 1.f);
                        cv.drawLine(static_cast<float>(x0), static_cast<float>(y1), static_cast<float>(x1), static_cast<float>(y0), {150, 175, 220, 150}, 1.f);
                    }
                }
                return;
            }

            // 4. Hazards (non-circular spikes/blocks, rotated or axis-aligned)
            if (s.type == Hazard || s.type == AnimatedHazard) {
                Color const fill{190, 36, 46, 115};
                Color const edge{255, 76, 86, 245};
                if (s.hasObb) {
                    std::pair<float, float> poly[4];
                    for (int i = 0; i < 4; ++i) poly[i] = {v.sx(s.obb.corner[i].x), v.sy(s.obb.corner[i].y)};
                    cv.fillPoly(poly, 4, fill);
                    cv.strokePoly(poly, 4, edge, 1.5f);
                } else {
                    int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                    int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                    int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                    int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                    cv.fillRect(x0, y0, x1, y1, fill);
                    cv.strokeRect(x0, y0, x1, y1, edge, 1);
                }
                return;
            }

            // 5. Orbs / Rings (distinguishable color, circle + icon + faint hitbox box)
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
                // Faint hitbox outline so exact orb activation rect is visible
                cv.strokeRect(x0, y0, x1, y1, {col.r, col.g, col.b, 85}, 1);
                float const cx = v.sx(s.rect.midX());
                float const cy = v.sy(s.rect.midY());
                float const r = std::max(4.f, std::min(s.rect.w, s.rect.h) * 0.36f * v.scale);
                Color const core = (s.type == DropRing) ? Color{18, 22, 32, 230} : Color{col.r, col.g, col.b, 95};
                cv.fillCircle(cx, cy, r, core);
                cv.strokeCircle(cx, cy, r, col, std::max(1.6f, std::min(2.6f, r * 0.18f)));
                if (s.type == DropRing || s.type == TeleportOrb) {
                    cv.strokeCircle(cx, cy, r * 0.55f, col, 1.3f);
                } else if (s.type == DashRing || s.type == GravityDashRing) {
                    float const rad = -s.rot * 0.017453292f;
                    float const dx = std::cos(rad) * r * 0.55f;
                    float const dy = -std::sin(rad) * r * 0.55f;
                    cv.drawLine(cx - dx, cy - dy, cx + dx, cy + dy, {255, 255, 255, 240}, 1.8f);
                } else if (s.type == SpiderOrb) {
                    cv.drawLine(cx, cy - r * 0.55f, cx, cy + r * 0.55f, {255, 255, 255, 230}, 1.6f);
                } else {
                    cv.fillCircle(cx, cy, std::max(1.8f, r * 0.32f), col);
                }
                return;
            }

            // 6. Pads (colored glowing bar + directional chevron)
            if (s.type == YellowJumpPad || s.type == PinkJumpPad || s.type == GravityPad || s.type == RedJumpPad ||
                s.type == SpiderPad) {
                Color const col = padColor(s.type);
                int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                cv.fillRect(x0, y0, x1, y1, {col.r, col.g, col.b, 145});
                cv.strokeRect(x0, y0, x1, y1, col, 2);
                float const cx = 0.5f * (x0 + x1);
                float const cy = 0.5f * (y0 + y1);
                float const cw = std::max(3.f, std::min(7.f, (x1 - x0) * 0.25f));
                cv.drawLine(cx - cw, cy + 2.f, cx, cy - 3.f, {255, 255, 255, 230}, 1.5f);
                cv.drawLine(cx, cy - 3.f, cx + cw, cy + 2.f, {255, 255, 255, 230}, 1.5f);
                return;
            }

            // 7. Coins / Collectibles
            if (s.type == SecretCoin || s.type == UserCoin || s.type == Collectible) {
                float const cx = v.sx(s.rect.midX());
                float const cy = v.sy(s.rect.midY());
                float const r = std::max(4.f, std::min(s.rect.w, s.rect.h) * 0.42f * v.scale);
                Color const gold = (s.type == SecretCoin) ? Color{255, 215, 50, 245} : Color{210, 225, 245, 235};
                cv.fillCircle(cx, cy, r, {gold.r, gold.g, gold.b, 90});
                cv.strokeCircle(cx, cy, r, gold, 1.8f);
                return;
            }

            // 8. Portals & Speed Portals (distinct color + crisp short tag)
            Color col;
            char const* tag = nullptr;
            portalStyle(s.type, s.id, col, tag);
            Color const fill{col.r, col.g, col.b, 50};
            if (s.hasObb) {
                std::pair<float, float> poly[4];
                for (int i = 0; i < 4; ++i) poly[i] = {v.sx(s.obb.corner[i].x), v.sy(s.obb.corner[i].y)};
                cv.fillPoly(poly, 4, fill);
                cv.strokePoly(poly, 4, col, 2.f);
            } else {
                int const x0 = static_cast<int>(std::lround(v.sx(s.rect.x)));
                int const y0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                int const x1 = static_cast<int>(std::lround(v.sx(s.rect.x + s.rect.w)));
                int const y1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                cv.fillRect(x0, y0, x1, y1, fill);
                cv.strokeRect(x0, y0, x1, y1, col, 2);
            }
            if (tag && v.scale >= 0.35f) {
                int const tw = cv.measureText(tag, 1);
                int const tx = static_cast<int>(std::lround(v.sx(s.rect.midX()))) - tw / 2;
                int const ry0 = static_cast<int>(std::lround(v.sy(s.rect.y + s.rect.h)));
                int const ry1 = static_cast<int>(std::lround(v.sy(s.rect.y)));
                int const ty = (ry1 - ry0 >= 18) ? (ry0 + 4) : (ry0 - 10);
                cv.fillRect(tx - 2, ty - 2, tx + tw + 2, ty + 8, {10, 12, 18, 200});
                cv.drawText(tx, ty, tag, col, 1, false);
            }
        }

        // Draws all 3 exact player hitboxes:
        //   1) Hazard AABB (playerRect)        -> Red
        //   2) Rotated Hazard OBB (playerObb)  -> Amber/Yellow
        //   3) Solid Inner Box (playerInner)   -> Cyan-Blue
        inline void drawPlayer3Hitboxes(Canvas& cv, View const& v, sim::Player const& p, char const* tag = nullptr) {
            sim::Rect const outer = sim::playerRect(p);
            sim::OBB const obb = makePlayerObb(p);
            sim::Rect const inner = sim::playerInnerRect(p);

            // 1. Outer / Hazard AABB (Red)
            int const ox0 = static_cast<int>(std::lround(v.sx(outer.x)));
            int const oy0 = static_cast<int>(std::lround(v.sy(outer.y + outer.h)));
            int const ox1 = static_cast<int>(std::lround(v.sx(outer.x + outer.w)));
            int const oy1 = static_cast<int>(std::lround(v.sy(outer.y)));
            cv.fillRect(ox0, oy0, ox1, oy1, {255, 55, 75, 38});
            cv.strokeRect(ox0, oy0, ox1, oy1, {255, 58, 78, 255}, 2);

            // 2. Rotated Hazard OBB (Amber/Yellow)
            std::pair<float, float> poly[4];
            for (int i = 0; i < 4; ++i) poly[i] = {v.sx(obb.corner[i].x), v.sy(obb.corner[i].y)};
            cv.strokePoly(poly, 4, {255, 198, 48, 245}, 1.7f);

            // 3. Inner Solid Crash Hitbox (Cyan-Blue)
            int const ix0 = static_cast<int>(std::lround(v.sx(inner.x)));
            int const iy0 = static_cast<int>(std::lround(v.sy(inner.y + inner.h)));
            int const ix1 = static_cast<int>(std::lround(v.sx(inner.x + inner.w)));
            int const iy1 = static_cast<int>(std::lround(v.sy(inner.y)));
            cv.fillRect(ix0, iy0, ix1, iy1, {56, 200, 255, 115});
            cv.strokeRect(ix0, iy0, ix1, iy1, {88, 224, 255, 255}, 2);

            if (tag) {
                int const tx = ox0;
                int const ty = oy0 - 11;
                int const tw = cv.measureText(tag, 1);
                cv.fillRect(tx - 2, ty - 2, tx + tw + 2, ty + 8, {10, 12, 18, 210});
                cv.drawText(tx, ty, tag, {245, 250, 255, 255}, 1, false);
            }
        }

        // Draws one compact player gamemode + size + gravity + input badge in the video HUD
        inline void drawModeBadge(Canvas& cv, int rightX, int y, char const* label, sim::Player const& p, bool holding) {
            ModeInfo const mi = modeInfoOf(p);
            std::string txt = std::string(label) + " " + mi.name;
            if (p.vehicleSize < 1.f) txt += " MINI";
            txt += p.isUpsideDown ? " G+" : " G-";
            char const* holdTxt = holding ? "HOLD" : " -- ";
            int const scale = 2;
            int const mainW = cv.measureText(txt, scale);
            int const holdW = cv.measureText(holdTxt, scale);
            int const pad = 10;
            int const boxW = mainW + holdW + pad * 3 + 12;
            int const boxH = 28;
            int const x0 = rightX - boxW;

            cv.fillRect(x0, y, rightX, y + boxH, {14, 18, 28, 220});
            cv.strokeRect(x0, y, rightX, y + boxH, {mi.color.r, mi.color.g, mi.color.b, 220}, 2);
            cv.fillRect(x0 + 2, y + 2, x0 + 8, y + boxH - 2, mi.color);
            cv.drawText(x0 + 14, y + 7, txt, {245, 248, 255, 255}, scale, true);

            int const hx0 = rightX - holdW - pad - 4;
            int const hx1 = rightX - 5;
            Color const hc = holding ? Color{46, 235, 125, 255} : Color{80, 92, 118, 160};
            cv.fillRect(hx0, y + 4, hx1, y + boxH - 4, holding ? Color{28, 110, 62, 230} : Color{28, 34, 48, 200});
            cv.strokeRect(hx0, y + 4, hx1, y + boxH - 4, hc, 1);
            cv.drawText(hx0 + 5, y + 7, holdTxt, hc, scale, false);
        }

        // Video HUD overlay
        inline void drawVideoHud(Canvas& cv, sim::Game const& g, sim::World const& w, int tick, double tps,
                                 uint8_t btn, bool showHitboxes) {
            double const pct = std::clamp(100.0 * static_cast<double>(g.p1.x) / std::max(1.0f, w.length), 0.0, 100.0);
            // Top-left info box
            char line1[160];
            std::snprintf(line1, sizeof line1, "%s  %.1f%%  T:%d  %.0f TPS",
                          w.levelName.empty() ? "LEVEL" : w.levelName.c_str(), pct, tick, tps);
            char line2[160];
            if (g.hazGap < 1e4f)
                std::snprintf(line2, sizeof line2, "X:%.0f Y:%.0f  GAP:%.1fPX%s", g.p1.x, g.p1.y, g.hazGap,
                              g.isDualMode ? (g.twoPlayerMode ? "  2P-DUAL" : "  DUAL") : "");
            else
                std::snprintf(line2, sizeof line2, "X:%.0f Y:%.0f%s", g.p1.x, g.p1.y,
                              g.isDualMode ? (g.twoPlayerMode ? "  2P-DUAL" : "  DUAL") : "");
            int const iw = std::max(cv.measureText(line1, 1), cv.measureText(line2, 1)) + 18;
            cv.fillRect(10, 10, 10 + iw, 44, {12, 16, 24, 215});
            cv.strokeRect(10, 10, 10 + iw, 44, {70, 88, 120, 210}, 1);
            cv.drawText(18, 16, line1, {240, 246, 255, 255}, 1, true);
            Color const gapCol = (g.hazGap < 2.f) ? Color{255, 95, 100, 255} : Color{175, 195, 225, 255};
            cv.drawText(18, 30, line2, gapCol, 1, true);

            // Top-center progress bar
            int const barW = std::min(320, cv.w / 4);
            int const bx0 = (cv.w - barW) / 2;
            cv.fillRect(bx0, 14, bx0 + barW, 24, {18, 22, 34, 210});
            int const fillW = static_cast<int>(std::lround(barW * (pct / 100.0)));
            if (fillW > 0) cv.fillRect(bx0 + 1, 15, bx0 + fillW - 1, 23, {46, 235, 125, 235});
            cv.strokeRect(bx0, 14, bx0 + barW, 24, {110, 130, 165, 220}, 1);

            // Top-right gamemode & 2P indicator
            bool const hold1 = (btn & 1u) != 0 || g.p1Btn;
            drawModeBadge(cv, cv.w - 10, 10, "P1", g.p1, hold1);
            if (g.isDualMode || g.twoPlayerMode) {
                bool const hold2 = g.twoPlayerMode ? ((btn & 2u) != 0 || g.p2Btn) : hold1;
                drawModeBadge(cv, cv.w - 10, 44, "P2", g.isDualMode ? g.p2 : g.p1, hold2);
            }

            // Status banner on death or completion
            if (g.died) {
                char msg[96];
                std::snprintf(msg, sizeof msg, "DEAD (UID %d) AT TICK %d", g.killerUid, tick);
                int const mw = cv.measureText(msg, 2) + 24;
                int const mx = (cv.w - mw) / 2;
                cv.fillRect(mx, 36, mx + mw, 64, {140, 20, 28, 230});
                cv.strokeRect(mx, 36, mx + mw, 64, {255, 90, 95, 255}, 2);
                cv.drawText(mx + 12, 43, msg, {255, 240, 240, 255}, 2, true);
            } else if (g.completed) {
                char const* msg = "LEVEL COMPLETE";
                int const mw = cv.measureText(msg, 2) + 24;
                int const mx = (cv.w - mw) / 2;
                cv.fillRect(mx, 36, mx + mw, 64, {20, 110, 58, 230});
                cv.strokeRect(mx, 36, mx + mw, 64, {65, 245, 135, 255}, 2);
                cv.drawText(mx + 12, 43, msg, {240, 255, 245, 255}, 2, true);
            }

            // Bottom-left compact hitbox legend
            if (showHitboxes) {
                int const ly = cv.h - 28;
                cv.fillRect(10, ly, 430, cv.h - 8, {12, 16, 24, 205});
                cv.strokeRect(10, ly, 430, cv.h - 8, {65, 80, 110, 190}, 1);
                cv.drawText(18, ly + 6, "PLAYER:", {200, 212, 232, 255}, 1, false);
                cv.fillRect(66, ly + 6, 74, ly + 13, {255, 58, 78, 255});
                cv.drawText(78, ly + 6, "HAZARD", {255, 150, 160, 255}, 1, false);
                cv.fillRect(124, ly + 6, 132, ly + 13, {255, 198, 48, 255});
                cv.drawText(136, ly + 6, "ROTATED", {255, 224, 135, 255}, 1, false);
                cv.fillRect(188, ly + 6, 196, ly + 13, {88, 224, 255, 255});
                cv.drawText(200, ly + 6, "SOLID", {160, 235, 255, 255}, 1, false);
                cv.drawText(242, ly + 6, "| SAW=CIRCLE  PORTAL/ORB/PAD", {175, 190, 215, 255}, 1, false);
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

    // Renders a horizontally long panoramic PNG covering the whole level (or the requested [from, to] slice).
    inline bool renderImage(sim::Game const& start, std::vector<uint8_t> const& plan, RenderOptions const& opt) {
        using namespace detail;
        if (!start.world || opt.imagePath.empty()) return false;
        sim::World const& w = *start.world;

        struct Sample {
            int tick = 0;
            float x1 = 0.f, y1 = 0.f;
            float x2 = 0.f, y2 = 0.f;
            bool dual = false;
            bool press1 = false, press2 = false;
            uint16_t modeKey1 = 0, modeKey2 = 0;
            sim::Player p1{};
            sim::Player p2{};
        };

        // Track dynamic (movable/toggleable) objects at the tick when the player is closest to them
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
        int killerUid = 0;

        if (!plan.empty()) {
            sim::Game g = start;
            samples.reserve(plan.size() + 1);
            sampleX.reserve(plan.size() + 1);
            uint8_t prevB = 0;
            for (size_t t = 0; t <= plan.size(); ++t) {
                uint8_t const b = t < plan.size() ? plan[t] : 0;
                Sample s;
                s.tick = static_cast<int>(t);
                s.x1 = g.p1.x;
                s.y1 = g.p1.y;
                s.x2 = g.p2.x;
                s.y2 = g.p2.y;
                s.dual = g.isDualMode;
                s.press1 = ((b & 1u) != 0) && ((prevB & 1u) == 0);
                s.press2 = ((b & 2u) != 0) && ((prevB & 2u) == 0);
                s.modeKey1 = modeStateKey(g.p1, g.isDualMode);
                s.modeKey2 = modeStateKey(g.p2, g.isDualMode);
                s.p1 = g.p1;
                s.p2 = g.p2;
                if (g.isDualMode) everDual = true;
                samples.push_back(s);
                sampleX.push_back(g.p1.x);

                // Sample moving/toggleable objects near player X (every 4 ticks or on last tick for speed)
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
                    killerUid = g.killerUid;
                    break;
                }
                sim::stepTick(g, b);
                prevB = b;
            }
        }

        int s0 = 0, s1 = 0;
        float xMin = 0.f, xMax = std::max(600.f, w.length);
        float yMin = 0.f, yMax = 360.f;
        if (!samples.empty()) {
            resolveRange(sampleX, w.length, opt, s0, s1);
            xMin = std::max(0.f, samples[s0].x1 - 90.f);
            xMax = samples[s1].x1 + 120.f;
            if (opt.fromPct < 0.0 && opt.fromTick < 0) xMin = 0.f;
            if (opt.toPct < 0.0 && opt.toTick < 0) xMax = std::max(xMax, w.length + 60.f);
            yMin = 1e9f;
            yMax = -1e9f;
            for (int i = s0; i <= s1; ++i) {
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
            if (opt.fromPct >= 0.0) xMin = static_cast<float>(opt.fromPct * 0.01 * w.length);
            if (opt.toPct >= 0.0) xMax = static_cast<float>(opt.toPct * 0.01 * w.length);
            yMin = 1e9f;
            yMax = -1e9f;
            for (sim::Obj const& o : w.objs) {
                if (!isRenderableObject(o) || o.disabled) continue;
                if (o.rect.maxX() < xMin || o.rect.x > xMax) continue;
                yMin = std::min(yMin, o.rect.y);
                yMax = std::max(yMax, o.rect.y + o.rect.h);
            }
            if (yMin > yMax) { yMin = 0.f; yMax = 360.f; }
            else { yMin = std::max(0.f, yMin - 90.f); yMax += 110.f; }
        }

        float const spanX = std::max(120.f, xMax - xMin);
        float const spanY = std::max(180.f, yMax - yMin);
        int const topBand = opt.showHud ? (everDual ? 54 : 38) : 0;

        float scale = static_cast<float>(1.5 * opt.zoom);
        if (opt.width > 0) {
            scale = static_cast<float>(opt.width) / spanX;
        } else {
            constexpr float kMaxAutoWidth = 24000.f;
            if (spanX * scale > kMaxAutoWidth) scale = kMaxAutoWidth / spanX;
            if (opt.height > 0 && opt.height > topBand + 40)
                scale = std::min(scale, static_cast<float>(opt.height - topBand) / spanY);
        }
        int const imgW = std::max(320, opt.width > 0 ? opt.width : static_cast<int>(std::ceil(spanX * scale)));
        int const imgH = std::max(180, opt.height > 0 ? opt.height : static_cast<int>(std::ceil(spanY * scale)) + topBand);

        Canvas cv(imgW, imgH);
        cv.clear({13, 15, 22, 255});

        View v;
        v.x0 = xMin;
        v.y1 = yMax + (topBand / std::max(0.01f, scale));
        v.scale = scale;
        v.w = imgW;
        v.h = imgH;

        // Subtle 5% vertical progress grid lines
        if (w.length > 0.f) {
            for (int pct = 0; pct <= 100; pct += 5) {
                float const gx = static_cast<float>(pct) * 0.01f * w.length;
                if (gx < xMin || gx > xMax) continue;
                int const px = static_cast<int>(std::lround(v.sx(gx)));
                cv.drawLine(static_cast<float>(px), static_cast<float>(topBand), static_cast<float>(px),
                            static_cast<float>(imgH), {42, 48, 66, 120}, 1.f);
            }
        }
        // Ground line y=0
        if (yMin <= 5.f) {
            float const gy = v.sy(0.f);
            cv.drawLine(0.f, gy, static_cast<float>(imgW), gy, {90, 110, 150, 190}, 2.f);
        }

        // Draw static objects
        if (opt.showObjects) {
            for (size_t i = 0; i < w.objs.size(); ++i) {
                sim::Obj const& o = w.objs[i];
                if (!isRenderableObject(o) || o.movable || o.toggleable) continue;
                ObjSnap const snap = snapshotObj(startMut, static_cast<int>(i));
                drawObjSnap(cv, v, snap, false);
            }
            // Draw moving / toggleable objects at their player-encounter snapshot
            for (ObjSnap const& snap : dynBestSnap) drawObjSnap(cv, v, snap, opt.showMovingGhosts);
        }

        // Draw path trails
        if (opt.showTrail && !samples.empty()) {
            // Subsample slightly only if super dense (<0.5px apart) to keep lines ultra crisp & fast
            auto drawTrail = [&](bool p2) {
                Color const col = p2 ? Color{56, 232, 255, 240} : Color{46, 245, 125, 245};
                float lx = -1e9f, ly = -1e9f;
                bool active = false;
                for (int i = s0; i <= s1; ++i) {
                    auto const& sp = samples[i];
                    if (p2 && !sp.dual) { active = false; continue; }
                    float const px = v.sx(p2 ? sp.x2 : sp.x1);
                    float const py = v.sy(p2 ? sp.y2 : sp.y1);
                    if (active) {
                        if (std::hypot(px - lx, py - ly) >= 0.7f || i == s1) {
                            cv.drawLine(lx, ly, px, py, col, std::max(1.5f, std::min(2.6f, scale * 1.15f)));
                            lx = px;
                            ly = py;
                        }
                    } else {
                        lx = px;
                        ly = py;
                        active = true;
                    }
                }
            };
            drawTrail(false);
            if (everDual) drawTrail(true);
        }

        // Draw periodic 3-hitbox player markers along the panoramic route (and at mode changes + end)
        if (opt.showHitboxes && !samples.empty()) {
            float const spacing = std::max(160.f, 220.f / std::max(0.25f, scale));
            float lastHitX = -1e9f;
            uint16_t prevMk1 = samples[s0].modeKey1;
            for (int i = s0; i <= s1; ++i) {
                auto const& sp = samples[i];
                bool const force = (i == s0 || i == s1 || sp.modeKey1 != prevMk1);
                prevMk1 = sp.modeKey1;
                if (!force && sp.x1 - lastHitX < spacing) continue;
                lastHitX = sp.x1;
                bool const sameSpot = sp.dual && std::hypot(sp.p1.x - sp.p2.x, sp.p1.y - sp.p2.y) < 12.f;
                drawPlayer3Hitboxes(cv, v, sp.p1, sameSpot ? "P1+P2" : (sp.dual ? "P1" : nullptr));
                if (sp.dual && !sameSpot) drawPlayer3Hitboxes(cv, v, sp.p2, "P2");
            }
        }

        // Top HUD: ruler + continuous gamemode strips (P1 + P2)
        if (opt.showHud) {
            cv.fillRect(0, 0, imgW - 1, topBand - 1, {14, 18, 28, 240});
            cv.drawLine(0.f, static_cast<float>(topBand - 1), static_cast<float>(imgW), static_cast<float>(topBand - 1),
                        {75, 92, 128, 230}, 1.f);
            // % ruler ticks along top row (y=2..14)
            if (w.length > 0.f) {
                for (int pct = 0; pct <= 100; pct += 5) {
                    float const gx = static_cast<float>(pct) * 0.01f * w.length;
                    if (gx < xMin || gx > xMax) continue;
                    int const px = static_cast<int>(std::lround(v.sx(gx)));
                    char buf[16];
                    std::snprintf(buf, sizeof buf, "%d%%", pct);
                    cv.drawText(px + 3, 4, buf, {190, 205, 230, 255}, 1, false);
                }
            }
            // Gamemode strips for P1 (y=18..34) and P2 (y=36..52 when everDual)
            if (!samples.empty()) {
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
                            int const rx0 = static_cast<int>(std::lround(v.sx(p2 ? sp.x2 : sp.x1)));
                            int const rx1 = static_cast<int>(std::lround(v.sx(p2 ? samples[i - 1].x2 : samples[i - 1].x1)));
                            if (rx1 > rx0 + 1) {
                                cv.fillRect(rx0, y0, rx1, y0 + 14, {mi.color.r, mi.color.g, mi.color.b, 55});
                                cv.strokeRect(rx0, y0, rx1, y0 + 14, {mi.color.r, mi.color.g, mi.color.b, 185}, 1);
                                std::string tag = std::string(p2 ? "P2:" : (everDual ? "P1:" : "")) + mi.name;
                                if (pl.vehicleSize < 1.f) tag += " MINI";
                                if (pl.isUpsideDown) tag += " G+";
                                if (rx1 - rx0 >= cv.measureText(tag, 1) + 8) {
                                    cv.drawText(rx0 + 4, y0 + 4, tag, mi.color, 1, true);
                                } else if (rx1 - rx0 >= cv.measureText(mi.shortName, 1) + 4) {
                                    cv.drawText(rx0 + 2, y0 + 4, mi.shortName, mi.color, 1, true);
                                }
                            }
                        }
                        segStart = i;
                    }
                };
                drawModeStrip(false, 18);
                if (everDual) drawModeStrip(true, 36);
            }

            // Compact legend at bottom-left
            int const ly = imgH - 22;
            char hdr[192];
            std::snprintf(hdr, sizeof hdr, "%s (%.0f TPS)%s | PLAYER: RED=HAZARD YEL=ROTATED BLU=SOLID",
                          w.levelName.empty() ? "LEVEL" : w.levelName.c_str(), w.tps,
                          endedDead ? " [DEAD]" : (plan.empty() ? " [MAP ONLY]" : ""));
            int const lw = std::min(imgW - 12, cv.measureText(hdr, 1) + 16);
            cv.fillRect(6, ly, 6 + lw, imgH - 4, {12, 16, 24, 215});
            cv.strokeRect(6, ly, 6 + lw, imgH - 4, {70, 88, 120, 200}, 1);
            cv.drawText(14, ly + 5, hdr, {225, 235, 250, 255}, 1, false);
        }

        bool const ok = writePng(opt.imagePath, cv);
        if (ok)
            std::printf("render image : %s (%dx%d, %.0f..%.0f x, %.0f..%.0f y)\n", opt.imagePath.c_str(), imgW, imgH,
                        xMin, xMax, yMin, yMax);
        else
            std::fprintf(stderr, "render image : failed to write %s\n", opt.imagePath.c_str());
        return ok;
    }

    // Renders a side-scrolling hitbox video (just like gameplay: camera follows player, live moving objects, 3 hitboxes, HUD).
    inline bool renderVideo(sim::Game const& start, std::vector<uint8_t> const& plan, RenderOptions const& opt) {
        using namespace detail;
        if (!start.world || opt.videoPath.empty()) return false;
        sim::World const& w = *start.world;
        double const tps = w.tps > 0.0 ? w.tps : 240.0;
        int const fps = std::clamp(opt.fps, 10, 240);
        int const vidW = (opt.width > 0 ? opt.width : 1280) & ~1;   // even for yuv420p
        int const vidH = (opt.height > 0 ? opt.height : 720) & ~1;
        double const playSpeed = opt.speed > 0.01 ? opt.speed : 1.0;

        // First quick pass to get full x trajectory (for --from/--to resolution and optional lookahead path)
        std::vector<float> allX1, allY1, allX2, allY2;
        std::vector<uint8_t> allDual;
        {
            sim::Game g = start;
            size_t const maxT = plan.empty() ? static_cast<size_t>(std::lround(tps * 10.0)) : plan.size();
            allX1.reserve(maxT + 1);
            allY1.reserve(maxT + 1);
            allX2.reserve(maxT + 1);
            allY2.reserve(maxT + 1);
            allDual.reserve(maxT + 1);
            for (size_t t = 0; t <= maxT; ++t) {
                allX1.push_back(g.p1.x);
                allY1.push_back(g.p1.y);
                allX2.push_back(g.p2.x);
                allY2.push_back(g.p2.y);
                allDual.push_back(g.isDualMode ? 1 : 0);
                if (g.died || g.completed || t == maxT) break;
                sim::stepTick(g, t < plan.size() ? plan[t] : 0);
            }
        }
        int startTick = 0, endTick = 0;
        resolveRange(allX1, w.length, opt, startTick, endTick);
        if (endTick <= startTick) {
            std::fprintf(stderr, "render video : empty tick range [%d, %d]\n", startTick, endTick);
            return false;
        }

        // Build ffmpeg command based on output extension
        auto endsWith = [](std::string const& s, char const* suf) {
            size_t const l = std::strlen(suf);
            return s.size() >= l && s.compare(s.size() - l, l, suf) == 0;
        };
        std::string codecArgs = "-c:v libx264 -pix_fmt yuv420p -crf 20 -preset fast -movflags +faststart";
        if (endsWith(opt.videoPath, ".webm"))
            codecArgs = "-c:v libvpx-vp9 -crf 30 -b:v 0 -pix_fmt yuv420p";
        else if (endsWith(opt.videoPath, ".gif"))
            codecArgs = "-vf split[s0][s1];[s0]palettegen[p];[s1][p]paletteuse";

        // Quote output path safely for sh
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

        // Pre-index renderable objects (static + dynamic)
        std::vector<int> renderObjs;
        renderObjs.reserve(w.objs.size());
        for (size_t i = 0; i < w.objs.size(); ++i)
            if (isRenderableObject(w.objs[i])) renderObjs.push_back(static_cast<int>(i));

        // Advance simulation to startTick
        sim::Game g = start;
        for (int t = 0; t < startTick && !g.died && !g.completed; ++t)
            sim::stepTick(g, t < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(t)] : 0);

        // Smooth GD-style camera state
        float camY = g.p1.y;
        float camZoom = g.cameraZoom > 0.1f ? g.cameraZoom : 1.f;
        double const ticksPerFrame = (tps * playSpeed) / static_cast<double>(fps);
        int curTick = startTick;
        Canvas cv(vidW, vidH);

        int framesWritten = 0;
        double nextTickD = static_cast<double>(startTick);
        // Hold last frame briefly (0.6s) on death or completion so viewer sees the outcome clearly
        int const tailHoldFrames = (endTick == static_cast<int>(allX1.size()) - 1) ? static_cast<int>(fps * 0.6) : 0;

        auto renderOneFrame = [&](int tickNow, uint8_t btnNow) {
            cv.clear({13, 15, 22, 255});

            // Camera target (GD style: player ~30% from left, smooth Y following mode ground bounds)
            float targetY = g.isDualMode ? 0.5f * (g.p1.y + g.p2.y) : g.p1.y;
            if (g.hasModeGround) {
                float const lo = sim::getMinPortalY(g);
                float const hi = sim::getMaxPortalY(g);
                if (hi > lo) targetY = 0.5f * (lo + hi);
            }
            float const targetZoom = (g.cameraZoom > 0.1f ? g.cameraZoom : 1.f);
            camY += (targetY - camY) * 0.18f;
            camZoom += (targetZoom - camZoom) * 0.15f;

            // GD logical view height is ~320 units at zoom 1.0
            float const baseScale = (static_cast<float>(vidH) / 340.f) * camZoom * static_cast<float>(opt.zoom);
            float const viewWorldW = static_cast<float>(vidW) / baseScale;
            float const viewWorldH = static_cast<float>(vidH) / baseScale;

            View v;
            v.scale = baseScale;
            v.w = vidW;
            v.h = vidH;
            v.x0 = g.p1.x - viewWorldW * 0.30f;
            v.y1 = camY + viewWorldH * 0.50f;
            if (v.y1 - viewWorldH < -30.f) v.y1 = viewWorldH - 30.f;

            // Subtle world grid (every 30 GD units = 1 block!)
            float const gridStartX = std::floor(v.x0 / 30.f) * 30.f;
            for (float gx = gridStartX; gx <= v.x0 + viewWorldW + 30.f; gx += 30.f) {
                float const px = v.sx(gx);
                cv.drawLine(px, 0.f, px, static_cast<float>(vidH), {24, 29, 42, 160}, 1.f);
            }
            float const gridStartY = std::floor((v.y1 - viewWorldH) / 30.f) * 30.f;
            for (float gy = gridStartY; gy <= v.y1 + 30.f; gy += 30.f) {
                float const py = v.sy(gy);
                cv.drawLine(0.f, py, static_cast<float>(vidW), py, {24, 29, 42, 160}, 1.f);
            }
            // Ground line y=0
            float const gndY = v.sy(0.f);
            if (gndY >= 0.f && gndY <= vidH)
                cv.drawLine(0.f, gndY, static_cast<float>(vidW), gndY, {100, 125, 175, 220}, 2.f);

            // Mode floor & ceiling dashed bounds
            if (opt.showModeBounds && g.hasModeGround) {
                float const loY = v.sy(sim::getMinPortalY(g));
                float const hiY = v.sy(sim::getMaxPortalY(g));
                if (loY >= 0.f && loY <= vidH) cv.drawDashedLine(0.f, loY, static_cast<float>(vidW), loY, {95, 165, 240, 130}, 1.2f, 8.f, 6.f);
                if (hiY >= 0.f && hiY <= vidH) cv.drawDashedLine(0.f, hiY, static_cast<float>(vidW), hiY, {95, 165, 240, 130}, 1.2f, 8.f, 6.f);
            }

            // Live objects (moving, rotating, scaling, toggled!)
            if (opt.showObjects) {
                float const visMinX = v.x0 - 120.f;
                float const visMaxX = v.x0 + viewWorldW + 120.f;
                for (int idx : renderObjs) {
                    sim::Obj const& o = w.objs[static_cast<size_t>(idx)];
                    // Fast reject static objects far outside the viewport
                    if (!o.movable && (o.rect.maxX() < visMinX || o.rect.x > visMaxX)) continue;
                    ObjSnap const snap = snapshotObj(g, idx);
                    drawObjSnap(cv, v, snap, false);
                }
            }

            // Path trail (faint lookahead + bright recent trail behind player!)
            if (opt.showTrail && !allX1.empty()) {
                int const backTicks = static_cast<int>(tps * 2.0);
                int const fwdTicks = static_cast<int>(tps * 2.5);
                int const tLo = std::max(0, tickNow - backTicks);
                int const tHi = std::min(static_cast<int>(allX1.size()) - 1, tickNow + fwdTicks);
                auto drawSideTrail = [&](bool p2) {
                    Color const pastCol = p2 ? Color{56, 232, 255, 235} : Color{46, 245, 125, 240};
                    Color const futCol = p2 ? Color{56, 232, 255, 80} : Color{46, 245, 125, 85};
                    float lx = 0.f, ly = 0.f;
                    bool have = false;
                    for (int t = tLo; t <= tHi; ++t) {
                        if (p2 && !allDual[t]) { have = false; continue; }
                        float const px = v.sx(p2 ? allX2[t] : allX1[t]);
                        float const py = v.sy(p2 ? allY2[t] : allY1[t]);
                        if (have && (std::hypot(px - lx, py - ly) >= 0.8f || t == tickNow || t == tHi)) {
                            cv.drawLine(lx, ly, px, py, t <= tickNow ? pastCol : futCol, t <= tickNow ? 2.2f : 1.3f);
                            lx = px;
                            ly = py;
                        } else if (!have) {
                            lx = px;
                            ly = py;
                            have = true;
                        }
                    }
                };
                drawSideTrail(false);
                if (g.isDualMode) drawSideTrail(true);
            }

            // Live 3 player hitboxes for P1 (and P2 in dual!)
            if (opt.showHitboxes) {
                bool const sameSpot = g.isDualMode && std::hypot(g.p1.x - g.p2.x, g.p1.y - g.p2.y) < 12.f;
                drawPlayer3Hitboxes(cv, v, g.p1, sameSpot ? "P1+P2" : (g.isDualMode ? "P1" : nullptr));
                if (g.isDualMode && !sameSpot) drawPlayer3Hitboxes(cv, v, g.p2, "P2");
            }

            // HUD overlay (gamemode, 2P indicator, progress bar, legend)
            if (opt.showHud) drawVideoHud(cv, g, w, tickNow, tps, btnNow, opt.showHitboxes);

            std::fwrite(cv.rgb.data(), 1, cv.rgb.size(), pipe);
            ++framesWritten;
        };

        while (true) {
            int const targetTick = std::min(endTick, static_cast<int>(std::lround(nextTickD)));
            while (curTick < targetTick && !g.died && !g.completed) {
                sim::stepTick(g, curTick < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(curTick)] : 0);
                ++curTick;
            }
            uint8_t const btnNow = curTick < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(curTick)] : 0;
            renderOneFrame(curTick, btnNow);
            if (curTick >= endTick || g.died || g.completed) break;
            nextTickD += ticksPerFrame;
        }
        uint8_t const finalBtn = curTick < static_cast<int>(plan.size()) ? plan[static_cast<size_t>(curTick)] : 0;
        for (int k = 0; k < tailHoldFrames; ++k) renderOneFrame(curTick, finalBtn);

#ifdef _WIN32
        int const rc = _pclose(pipe);
#else
        int const rc = pclose(pipe);
#endif
        if (rc == 0) {
            std::printf("render video : %s (%dx%d @ %d fps, %d frames, %.1f s, ticks %d..%d)\n",
                        opt.videoPath.c_str(), vidW, vidH, fps, framesWritten,
                        static_cast<double>(framesWritten) / fps, startTick, curTick);
            return true;
        }
        std::fprintf(stderr, "render video : ffmpeg exited with code %d\n", rc);
        return false;
    }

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

}  // namespace ap::render
