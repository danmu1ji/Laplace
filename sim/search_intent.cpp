// The intended way, read from the level: gates between two free standing obstacles, and the portals of two player
// sections, each of which belongs to one of the players.

#include "search_internal.hpp"


namespace ap::sim {
    namespace search_impl {
        namespace {
            constexpr float kNone = 1e30f;
            constexpr float kAround = 45.f;   // widest way around a gate that counts as squeezing past it
            constexpr float kWider = 1.75f;   // a way around this much wider than the gate may be the way itself
            constexpr float kSlack = 4.f;     // a gate the player only just fits through is left alone
            constexpr float kOpen = 22.f;     // free space on both sides of a wall of spikes
            constexpr float kPullAhead = 450.f;
            constexpr float kPullStep = 10.f;
            constexpr float kLane = 200.f;    // furthest portal that belongs to a lane next to a player

            struct Box {
                float x0, y0, x1, y1;
                bool round = false;  // saw
            };

            Box boxOf(Obj const& o) { return {o.rect.x, o.rect.y, o.rect.x + o.rect.w, o.rect.y + o.rect.h, o.radius > 0.f}; }

            bool touch(Box const& a, Box const& b, float gap) {
                return a.x0 <= b.x1 + gap && b.x0 <= a.x1 + gap && a.y0 <= b.y1 + gap && b.y0 <= a.y1 + gap;
            }

            int rootOf(std::vector<int>& up, int i) {
                while (up[static_cast<size_t>(i)] != i) i = up[static_cast<size_t>(i)] = up[static_cast<size_t>(up[static_cast<size_t>(i)])];
                return i;
            }

            // boxes by the grid cells they cover, so that "which boxes reach into this rectangle" is cheap
            struct BoxGrid {
                static constexpr size_t kMaxCells = size_t{1} << 21;  // and no more than a few per box
                static constexpr int kMaxSpan = 64;  // a box over more cells than this is looked at every time
                float minX = 0.f, minY = 0.f, inv = 0.f;
                int nx = 0, ny = 0;
                std::vector<uint32_t> off, items, wide;

                // monotonic, so a box and a query that overlap share a cell
                int cellAt(float v, float lo, int n) const {
                    return static_cast<int>(std::clamp((v - lo) * inv, 0.f, static_cast<float>(n - 1)));
                }

                void build(std::vector<Box> const& boxes) {
                    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
                    for (Box const& b : boxes) {
                        x0 = std::min(x0, b.x0);
                        y0 = std::min(y0, b.y0);
                        x1 = std::max(x1, b.x1);
                        y1 = std::max(y1, b.y1);
                    }
                    if (!(x0 <= x1 && y0 <= y1)) return;
                    minX = x0;
                    minY = y0;
                    double w = 0, h = 0;
                    for (float cell = 32.f;; cell *= 2.f) {
                        inv = 1.f / cell;
                        w = std::floor((static_cast<double>(x1) - x0) / cell) + 1;
                        h = std::floor((static_cast<double>(y1) - y0) / cell) + 1;
                        if (w * h <= static_cast<double>(std::min(kMaxCells, size_t{4} * boxes.size() + 64))) break;
                        if (!std::isfinite(w * h)) {
                            wide.resize(boxes.size());
                            for (size_t i = 0; i < wide.size(); ++i) wide[i] = static_cast<uint32_t>(i);
                            return;
                        }
                    }
                    nx = static_cast<int>(w);
                    ny = static_cast<int>(h);
                    off.assign(static_cast<size_t>(nx) * static_cast<size_t>(ny) + 1, 0);
                    auto eachCell = [&](Box const& b, auto const& f) {
                        int const cx0 = cellAt(b.x0, minX, nx), cx1 = cellAt(b.x1, minX, nx);
                        int const cy0 = cellAt(b.y0, minY, ny), cy1 = cellAt(b.y1, minY, ny);
                        if (static_cast<long>(cx1 - cx0 + 1) * (cy1 - cy0 + 1) > kMaxSpan) return false;
                        for (int cy = cy0; cy <= cy1; ++cy)
                            for (int cx = cx0; cx <= cx1; ++cx) f(static_cast<size_t>(cy) * static_cast<size_t>(nx) + static_cast<size_t>(cx));
                        return true;
                    };
                    for (size_t i = 0; i < boxes.size(); ++i)
                        if (!eachCell(boxes[i], [&](size_t c) { ++off[c]; })) wide.push_back(static_cast<uint32_t>(i));
                    for (size_t c = 1; c < off.size(); ++c) off[c] += off[c - 1];
                    items.resize(off.back());
                    // from the ends down, which leaves `off` at the starts
                    for (size_t i = boxes.size(); i-- > 0;)
                        eachCell(boxes[i], [&](size_t c) { items[--off[c]] = static_cast<uint32_t>(i); });
                }

                // calls `f` on the boxes that touch the rectangle until it returns true; a box may come more than once
                template <class F>
                bool any(std::vector<Box> const& boxes, float x0, float y0, float x1, float y1, F&& f) const {
                    auto look = [&](uint32_t i) {
                        Box const& b = boxes[i];
                        return b.x0 <= x1 && b.x1 >= x0 && b.y0 <= y1 && b.y1 >= y0 && f(b);
                    };
                    for (uint32_t i : wide)
                        if (look(i)) return true;
                    if (nx == 0) return false;
                    int const cx0 = cellAt(x0, minX, nx), cx1 = cellAt(x1, minX, nx);
                    int const cy0 = cellAt(y0, minY, ny), cy1 = cellAt(y1, minY, ny);
                    for (int cy = cy0; cy <= cy1; ++cy) {
                        size_t const row = static_cast<size_t>(cy) * static_cast<size_t>(nx);
                        for (uint32_t p = off[row + static_cast<size_t>(cx0)], e = off[row + static_cast<size_t>(cx1) + 1]; p < e; ++p)
                            if (look(items[p])) return true;
                    }
                    return false;
                }
            };

            // Open-addressing 2D spatial hash grid mapping (cellX, cellY) -> linked list of box indices.
            struct SpatialGrid2D {
                static constexpr float kCell = 64.f;
                std::vector<uint64_t> keys;
                std::vector<int> heads;
                std::vector<int> next;
                size_t mask = 0;

                static inline uint64_t cellKey(int32_t cx, int32_t cy) noexcept {
                    return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cy);
                }
                static inline uint64_t mix(uint64_t k) noexcept {
                    k ^= k >> 33;
                    k *= 0xff51afd7ed558ccdULL;
                    k ^= k >> 33;
                    k *= 0xc4ceb9fe1a85ec53ULL;
                    k ^= k >> 33;
                    return k;
                }

                void init(size_t expectedItems) {
                    size_t cap = 64;
                    while (cap < expectedItems * 2 + 16) cap <<= 1;
                    mask = cap - 1;
                    keys.assign(cap, 0);
                    heads.assign(cap, -1);
                    next.clear();
                }

                void insert(int idx, int32_t cx, int32_t cy) {
                    if (static_cast<size_t>(idx) >= next.size()) next.resize(static_cast<size_t>(idx) + 1, -1);
                    uint64_t const k = cellKey(cx, cy);
                    size_t slot = static_cast<size_t>(mix(k)) & mask;
                    while (heads[slot] != -1 && keys[slot] != k) slot = (slot + 1) & mask;
                    keys[slot] = k;
                    next[static_cast<size_t>(idx)] = heads[slot];
                    heads[slot] = idx;
                }

                int headAt(int32_t cx, int32_t cy) const noexcept {
                    if (heads.empty()) return -1;
                    uint64_t const k = cellKey(cx, cy);
                    size_t slot = static_cast<size_t>(mix(k)) & mask;
                    while (heads[slot] != -1) {
                        if (keys[slot] == k) return heads[slot];
                        slot = (slot + 1) & mask;
                    }
                    return -1;
                }
            };

            struct U64Set {
                std::vector<uint64_t> table;
                size_t mask = 0;
                bool hasSentinel = false;
                static constexpr uint64_t kEmpty = ~0ULL;

                void init(size_t expected) {
                    size_t cap = 64;
                    while (cap < expected * 2 + 16) cap <<= 1;
                    mask = cap - 1;
                    table.assign(cap, kEmpty);
                    hasSentinel = false;
                }
                void insert(uint64_t k) noexcept {
                    if (k == kEmpty) {
                        hasSentinel = true;
                        return;
                    }
                    size_t slot = static_cast<size_t>(SpatialGrid2D::mix(k)) & mask;
                    while (table[slot] != kEmpty && table[slot] != k) slot = (slot + 1) & mask;
                    table[slot] = k;
                }
                bool contains(uint64_t k) const noexcept {
                    if (k == kEmpty) return hasSentinel;
                    size_t slot = static_cast<size_t>(SpatialGrid2D::mix(k)) & mask;
                    while (table[slot] != kEmpty) {
                        if (table[slot] == k) return true;
                        slot = (slot + 1) & mask;
                    }
                    return false;
                }
            };
        }

        // rows, columns and staggered walls of spikes: a line between each two neighbours
        template <class Near>
        void buildFencesOf(std::vector<Box> const& hazards, BoxGrid const& hazIdx, Near const& wallIn,
                           std::vector<IntentMap::Fence>& fences) {
            struct Link {
                int a, b;
            };
            std::vector<Link> links;
            std::vector<int> up(hazards.size());
            std::vector<int> count(hazards.size(), 1);
            for (size_t i = 0; i < up.size(); ++i) up[i] = static_cast<int>(i);

            // Grid of small non-round hazards (the only ones that form fence links or satisfy isThere).
            SpatialGrid2D smallGrid;
            size_t smallCount = 0;
            for (Box const& h : hazards)
                if (!h.round && h.x1 - h.x0 <= 40.f && h.y1 - h.y0 <= 40.f) ++smallCount;
            if (smallCount == 0) return;
            smallGrid.init(smallCount);
            smallGrid.next.assign(hazards.size(), -1);
            auto cellOf = [](float v) -> int32_t { return static_cast<int32_t>(std::floor(v / SpatialGrid2D::kCell)); };
            for (size_t i = 0; i < hazards.size(); ++i) {
                Box const& h = hazards[i];
                if (h.round || h.x1 - h.x0 > 40.f || h.y1 - h.y0 > 40.f) continue;
                smallGrid.insert(static_cast<int>(i), cellOf((h.x0 + h.x1) * 0.5f), cellOf((h.y0 + h.y1) * 0.5f));
            }

            // a spike about where the wall would go on: in a tunnel, the next one across is a wall or nothing
            auto isThere = [&](float x, float y, float dy) {
                int32_t const cx0 = cellOf(x - 12.f);
                int32_t const cx1 = cellOf(x + 12.f);
                int32_t const cy0 = cellOf(y - dy);
                int32_t const cy1 = cellOf(y + dy);
                for (int32_t cx = cx0; cx <= cx1; ++cx) {
                    for (int32_t cy = cy0; cy <= cy1; ++cy) {
                        for (int idx = smallGrid.headAt(cx, cy); idx >= 0; idx = smallGrid.next[static_cast<size_t>(idx)]) {
                            Box const& b = hazards[static_cast<size_t>(idx)];
                            if (std::fabs((b.x0 + b.x1) * 0.5f - x) < 12.f && std::fabs((b.y0 + b.y1) * 0.5f - y) < dy)
                                return true;
                        }
                    }
                }
                return false;
            };
            auto goesOn = [&](Box const& a, Box const& b) {
                float const ax = (a.x0 + a.x1) * 0.5f, ay = (a.y0 + a.y1) * 0.5f;
                float const bx = (b.x0 + b.x1) * 0.5f, by = (b.y0 + b.y1) * 0.5f;
                float const dy = std::fabs(by - ay) < 14.f ? 20.f : 12.f;  // a row may be uneven
                return isThere(2.f * bx - ax, 2.f * by - ay, dy) || isThere(2.f * ax - bx, 2.f * ay - by, dy);
            };
            // room to come from and to go to, on both sides: next to a wall it is only a pocket
            auto open = [&](IntentMap::Fence const& f) {
                float const mx = (f.x0 + f.x1) * 0.5f, my = (f.y0 + f.y1) * 0.5f;
                bool const flat = std::fabs(f.x1 - f.x0) >= std::fabs(f.y1 - f.y0);
                auto blocks = [&](Box const& o) {
                    if (flat ? (o.x0 > mx + 1.f || o.x1 < mx - 1.f) : (o.y0 > my + 1.f || o.y1 < my - 1.f)) return false;
                    float const lo = flat ? o.y0 - my : o.x0 - mx;
                    float const hi = flat ? o.y1 - my : o.x1 - mx;
                    return lo < kOpen && hi > -kOpen;
                };
                // what `blocks` can say yes to, with a pixel to spare
                float const rx = (flat ? 1.f : kOpen) + 1.f, ry = (flat ? kOpen : 1.f) + 1.f;
                if (wallIn(mx - rx, my - ry, mx + rx, my + ry, blocks)) return false;
                // hazards that start far back don't count
                return !hazIdx.any(hazards, mx - rx, my - ry, mx + rx, my + ry,
                                   [&](Box const& h) { return h.x0 >= mx - kOpen - 200.f && blocks(h); });
            };
            std::vector<int> beside;
            for (size_t i = 0; i < hazards.size(); ++i) {
                Box const& a = hazards[i];
                if (a.round || a.x1 - a.x0 > 40.f || a.y1 - a.y0 > 40.f) continue;  // saws are no wall
                float const acx = (a.x0 + a.x1) * 0.5f;
                float const acy = (a.y0 + a.y1) * 0.5f;
                beside.clear();
                // centres at most 31 apart either way
                for (int32_t cx = cellOf(acx - 32.f), cx1 = cellOf(acx + 32.f); cx <= cx1; ++cx)
                    for (int32_t cy = cellOf(acy - 32.f), cy1 = cellOf(acy + 32.f); cy <= cy1; ++cy)
                        for (int j = smallGrid.headAt(cx, cy); j > static_cast<int>(i); j = smallGrid.next[static_cast<size_t>(j)])
                            beside.push_back(j);
                std::sort(beside.begin(), beside.end());  // the order of the links decides ties between fences
                for (int j : beside) {
                    Box const& b = hazards[static_cast<size_t>(j)];
                    float const dx = std::fabs((a.x0 + a.x1) - (b.x0 + b.x1)) * 0.5f;
                    float const dy = std::fabs((a.y0 + a.y1) - (b.y0 + b.y1)) * 0.5f;
                    if (dx > 31.f || dy > 31.f || dx + dy < 1.f) continue;
                    bool const same = std::fabs((a.x1 - a.x0) - (b.x1 - b.x0)) < 1.f && std::fabs((a.y1 - a.y0) - (b.y1 - b.y0)) < 1.f;
                    if ((dy > 14.f && !same) || !goesOn(a, b)) continue;
                    links.push_back({static_cast<int>(i), j});
                    int const ra = rootOf(up, static_cast<int>(i));
                    int const rb = rootOf(up, j);
                    if (ra == rb) continue;
                    up[static_cast<size_t>(rb)] = ra;
                    count[static_cast<size_t>(ra)] += count[static_cast<size_t>(rb)];
                }
            }
            for (Link const& l : links) {
                if (count[static_cast<size_t>(rootOf(up, l.a))] < 4) continue;
                Box const& a = hazards[static_cast<size_t>(l.a)];
                Box const& b = hazards[static_cast<size_t>(l.b)];
                IntentMap::Fence f{(a.x0 + a.x1) * 0.5f, (a.y0 + a.y1) * 0.5f, (b.x0 + b.x1) * 0.5f, (b.y0 + b.y1) * 0.5f};
                if (f.x0 > f.x1) f = {f.x1, f.y1, f.x0, f.y0};
                if (open(f)) fences.push_back(f);
            }
            std::sort(fences.begin(), fences.end(), [](IntentMap::Fence const& a, IntentMap::Fence const& b) { return a.x0 < b.x0; });
        }

        void IntentMap::build(World const& w) {
            gates.clear();
            fences.clear();
            lanePortals.clear();

            // walls sorted by x, and hazards that never move
            std::vector<Box> walls;
            std::vector<Box> hazards;
            walls.reserve(w.objs.size() / 4);
            hazards.reserve(w.objs.size() / 4);
            for (auto const& o : w.objs) {
                if (o.disabled || o.rect.w > 3000.f || o.rect.h > 3000.f) continue;
                if (o.type == Solid || o.type == Slope) {
                    walls.push_back(boxOf(o));
                } else if (o.type == Hazard && !o.movable && o.rect.w > 0.f && o.rect.h > 0.f) {
                    hazards.push_back(boxOf(o));
                }
            }
            auto byX = [](Box const& a, Box const& b) { return a.x0 != b.x0 ? a.x0 < b.x0 : a.y0 < b.y0; };
            std::sort(walls.begin(), walls.end(), byX);
            std::sort(hazards.begin(), hazards.end(), byX);

            BoxGrid wallIdx;
            wallIdx.build(walls);
            BoxGrid hazIdx;
            hazIdx.build(hazards);

            auto wallIn = [&](float x0, float y0, float x1, float y1, auto const& f) { return wallIdx.any(walls, x0, y0, x1, y1, f); };

            // hazards that touch are one obstacle, and so is a wall of the same spikes one grid cell apart
            auto stacked = [](Box const& a, Box const& b) {
                return !a.round && !b.round && std::fabs((a.x1 - a.x0) - (b.x1 - b.x0)) < 1.f && std::fabs((a.y1 - a.y0) - (b.y1 - b.y0)) < 1.f &&
                       std::fabs(a.x0 - b.x0) < 31.f && std::fabs(a.y0 - b.y0) < 31.f;
            };
            std::vector<int> up(hazards.size());
            for (size_t i = 0; i < up.size(); ++i) up[i] = static_cast<int>(i);

            // 2D spatial grid for normal hazards (<= 60 px wide and tall), by their centres
            SpatialGrid2D mergeGrid;
            std::vector<int> wideHaz;
            auto cellOf = [](float v) -> int32_t { return static_cast<int32_t>(std::floor(v / SpatialGrid2D::kCell)); };
            mergeGrid.init(hazards.size());
            mergeGrid.next.assign(hazards.size(), -1);
            for (size_t i = 0; i < hazards.size(); ++i) {
                Box const& h = hazards[i];
                if (h.x1 - h.x0 > 60.f || h.y1 - h.y0 > 60.f) {
                    wideHaz.push_back(static_cast<int>(i));
                } else {
                    mergeGrid.insert(static_cast<int>(i), cellOf((h.x0 + h.x1) * 0.5f), cellOf((h.y0 + h.y1) * 0.5f));
                }
            }
            for (size_t i = 0; i < hazards.size(); ++i) {
                Box const& a = hazards[i];
                // few hazards in reach along x, or a wide one: going through them in order is the cheapest
                float const last = std::max(a.x1 + 3.f, a.x0 + 31.f);
                if (a.x1 - a.x0 > 60.f || a.y1 - a.y0 > 60.f || i + 64 >= hazards.size() || hazards[i + 64].x0 > last) {
                    for (size_t j = i + 1; j < hazards.size() && hazards[j].x0 <= last; ++j)
                        if (touch(a, hazards[j], 3.f) || stacked(a, hazards[j]))
                            up[static_cast<size_t>(rootOf(up, static_cast<int>(j)))] = rootOf(up, static_cast<int>(i));
                    continue;
                }
                // how far the centre of a box of 60 or less can be and still touch this one or stack on it
                float const acx = (a.x0 + a.x1) * 0.5f, acy = (a.y0 + a.y1) * 0.5f;
                float const rx = (a.x1 - a.x0) * 0.5f + 34.f, ry = (a.y1 - a.y0) * 0.5f + 34.f;
                for (int32_t cx = cellOf(acx - rx), cx1 = cellOf(acx + rx); cx <= cx1; ++cx) {
                    for (int32_t cy = cellOf(acy - ry), cy1 = cellOf(acy + ry); cy <= cy1; ++cy) {
                        // the boxes were put in front in rising order, so the later ones come first
                        for (int j = mergeGrid.headAt(cx, cy); j > static_cast<int>(i); j = mergeGrid.next[static_cast<size_t>(j)]) {
                            if (touch(a, hazards[static_cast<size_t>(j)], 3.f) || stacked(a, hazards[static_cast<size_t>(j)]))
                                up[static_cast<size_t>(rootOf(up, j))] = rootOf(up, static_cast<int>(i));
                        }
                    }
                }
                for (int j : wideHaz) {
                    if (static_cast<size_t>(j) <= i) continue;
                    if (touch(a, hazards[static_cast<size_t>(j)], 3.f) || stacked(a, hazards[static_cast<size_t>(j)]))
                        up[static_cast<size_t>(rootOf(up, j))] = rootOf(up, static_cast<int>(i));
                }
            }

            buildFencesOf(hazards, hazIdx, wallIn, fences);

            std::vector<int> rootToMerged(hazards.size(), -1);
            std::vector<Box> all;
            all.reserve(hazards.size());
            for (size_t i = 0; i < hazards.size(); ++i) {
                int const r = rootOf(up, static_cast<int>(i));
                int mi = rootToMerged[static_cast<size_t>(r)];
                if (mi < 0) {
                    mi = static_cast<int>(all.size());
                    rootToMerged[static_cast<size_t>(r)] = mi;
                    all.push_back(hazards[i]);
                } else {
                    Box& b = all[static_cast<size_t>(mi)];
                    b = {std::min(b.x0, hazards[i].x0), std::min(b.y0, hazards[i].y0),
                         std::max(b.x1, hazards[i].x1), std::max(b.y1, hazards[i].y1), b.round};
                }
            }

            // free standing: not on a wall, not one of a long row of the same thing (the edge of the play area)
            std::sort(all.begin(), all.end(), byX);
            BoxGrid allIdx;
            allIdx.build(all);
            U64Set places;
            places.init(all.size());
            auto place = [](float x, float y) {
                return (static_cast<uint64_t>(static_cast<uint32_t>(std::lround(x))) << 32) | static_cast<uint32_t>(std::lround(y));
            };
            for (Box const& b : all) places.insert(place((b.x0 + b.x1) * 0.5f, (b.y0 + b.y1) * 0.5f));
            auto inRow = [&](Box const& b) {
                float const x = (b.x0 + b.x1) * 0.5f;
                float const y = (b.y0 + b.y1) * 0.5f;
                int n = 1;
                for (int side : {-1, 1})
                    for (int k = 1; k <= 4; ++k) {
                        bool any = false;
                        for (int dx = -1; dx <= 1 && !any; ++dx)
                            for (int dy = -1; dy <= 1 && !any; ++dy)
                                any = places.contains(place(x + static_cast<float>(side * k * 30 + dx), y + static_cast<float>(dy)));
                        if (!any) break;
                        ++n;
                    }
                return n >= 4;
            };
            std::vector<Box> free;
            free.reserve(all.size());
            for (Box const& b : all) {
                if (b.x1 - b.x0 > 200.f || inRow(b)) continue;
                if (!wallIn(b.x0 - 4.f, b.y0 - 5.f, b.x1 + 4.f, b.y1 + 5.f, [&](Box const& o) { return touch(b, o, 4.f); }))
                    free.push_back(b);
            }

            // free is sorted by x0 and every box has width <= 200.f.
            for (size_t i = 0; i < free.size(); ++i) {
                Box const& a = free[i];
                auto itJ = std::lower_bound(free.begin(), free.end(), a.x0 - 200.f,
                                            [](Box const& b, float x) { return b.x0 < x; });
                for (size_t j = static_cast<size_t>(itJ - free.begin()); j < free.size(); ++j) {
                    Box const& b = free[j];
                    if (b.x0 > a.x1) break;
                    if (b.y0 <= a.y1) continue;  // `b` is the one above
                    float const x0 = std::max(a.x0, b.x0);
                    float const x1 = std::min(a.x1, b.x1);
                    if (x1 - x0 < 0.5f * std::min(a.x1 - a.x0, b.x1 - b.x0)) continue;
                    Gate gate{(x0 + x1) * 0.5f, a.y1, b.y0, -kNone, kNone};
                    if (gate.hi - gate.lo < 8.f || gate.hi - gate.lo > 100.f) continue;
                    // the ways around: from an obstacle to the next wall or hazard past it (hazards of a row are 30 apart)
                    // room past `kAround` is cut off below, so nothing farther from the pair matters
                    float const yLo = a.y0 - kAround - 1.f, yHi = b.y1 + kAround + 1.f;
                    bool blocked = false;
                    auto bound = [&](Box const& h) {
                        if (h.y1 <= a.y0) gate.roomLo = std::max(gate.roomLo, h.y1);
                        if (h.y0 >= b.y1) gate.roomHi = std::min(gate.roomHi, h.y0);
                    };
                    allIdx.any(all, gate.x - 15.f, yLo, gate.x + 15.f, yHi, [&](Box const& h) {
                        if (h.x1 >= gate.x && h.x0 <= gate.x && h.y0 < gate.hi - 1.f && h.y1 > gate.lo + 1.f) blocked = true;
                        bound(h);
                        return blocked;
                    });
                    if (blocked) continue;
                    wallIn(gate.x, yLo, gate.x, yHi, [&](Box const& o) {
                        if (o.y0 < gate.hi && o.y1 > gate.lo) blocked = true;
                        bound(o);
                        return blocked;
                    });
                    // a wide way around may well be the way
                    float const around = std::min(kAround, kWider * (gate.hi - gate.lo));
                    if (a.y0 - gate.roomLo > around) gate.roomLo = a.y0;
                    if (gate.roomHi - b.y1 > around) gate.roomHi = b.y1;
                    if (!blocked) gates.push_back(gate);
                }
            }
            std::sort(gates.begin(), gates.end(), [](Gate const& a, Gate const& b) { return a.x < b.x; });

            if (!w.twoPlayer) return;
            for (size_t i = 0; i < w.objs.size(); ++i) {
                Obj const& o = w.objs[i];
                if (o.disabled || o.movable) continue;
                bool const kind = o.isSpeedPortal() || isGameModePortal(o.type) || o.type == NormalGravityPortal ||
                                  o.type == InverseGravityPortal || o.type == RegularSizePortal || o.type == MiniSizePortal;
                if (!kind) continue;
                Box const b = boxOf(o);
                lanePortals.push_back({b.x1, b.y0, b.y1, o.id, {static_cast<int>(i)}});
            }
            // a tall stack or a long row of the same portal is one portal
            std::sort(lanePortals.begin(), lanePortals.end(), [](LanePortal const& a, LanePortal const& b) {
                return a.x != b.x ? a.x < b.x : a.yLo < b.yLo;
            });
            std::vector<LanePortal> out;
            for (LanePortal& p : lanePortals) {
                bool joined = false;
                for (size_t k = out.size(); k-- > 0 && out.size() - k <= 24 && !joined;) {
                    LanePortal& o = out[k];
                    if (o.x < p.x - 65.f || o.id != p.id || p.yLo > o.yHi + 6.f || o.yLo > p.yHi + 6.f) continue;
                    o.yLo = std::min(o.yLo, p.yLo);
                    o.yHi = std::max(o.yHi, p.yHi);
                    o.members.push_back(p.members[0]);
                    o.x = std::max(o.x, p.x);
                    joined = true;
                }
                if (!joined) out.push_back(std::move(p));
            }
            std::sort(out.begin(), out.end(), [](LanePortal const& a, LanePortal const& b) { return a.x < b.x; });
            lanePortals = std::move(out);
        }

        // true if a two player section has a portal for one of the players in the next few blocks
        bool IntentMap::lanesAhead(float x) const {
            auto const it = std::upper_bound(lanePortals.begin(), lanePortals.end(), x, [](float at, LanePortal const& a) { return at < a.x; });
            return it != lanePortals.end() && it->x < x + kPullAhead;
        }

        // true if the way from (x0, y0) to (x1, y1) goes through a wall of spikes
        bool IntentMap::crossesFence(float x0, float y0, float x1, float y1) const {
            auto it = std::lower_bound(fences.begin(), fences.end(), x0 - 32.f, [](Fence const& f, float x) { return f.x0 < x; });
            auto side = [](float ax, float ay, float bx, float by, float x, float y) { return (bx - ax) * (y - ay) - (by - ay) * (x - ax); };
            for (; it != fences.end() && it->x0 <= x1; ++it) {
                if (it->x1 < x0) continue;
                float const a = side(it->x0, it->y0, it->x1, it->y1, x0, y0);
                float const b = side(it->x0, it->y0, it->x1, it->y1, x1, y1);
                float const c = side(x0, y0, x1, y1, it->x0, it->y0);
                float const d = side(x0, y0, x1, y1, it->x1, it->y1);
                if ((a < 0.f) != (b < 0.f) && (c < 0.f) != (d < 0.f)) return true;
            }
            return false;
        }

        // what a state pays for leaving the intended way this tick: a gate flown around, or a portal of a two player
        // section that neither player took
        int IntentMap::cost(Game const& g, float prevX, float prevY, float prevY2, SearchOptions const& opt, Pass (&passes)[2], float* missedLane) const {
            Player const& p = g.p1;
            if (p.isSideways || g.isPlatformer || !(prevX < p.x) || p.x - prevX > 100.f) return 0;
            int cost = 0;
            // through a wall of spikes and on; a tip that dips between two spikes and comes back is no way through
            auto wall = [&](Player const& q, float y, Pass& pass) {
                if (std::fabs(q.y - y) > 30.f) {  // teleport
                    pass = {};
                } else if (crossesFence(prevX, y, q.x, q.y)) {
                    pass = pass.x > q.x - 90.f ? Pass{} : Pass{q.x, q.y};
                } else if (pass.x > -1e29f && (std::fabs(q.y - pass.y) > 20.f || q.x - pass.x > 45.f)) {
                    pass = {};
                    cost += opt.missedPortalCost * 2;
                }
            };
            if (!fences.empty()) {
                wall(g.p1, prevY, passes[0]);
                if (g.isDualMode) wall(g.p2, prevY2, passes[1]);
            }
            auto flies = [](Player const& q) { return q.isShip || q.isBird || q.isDart || q.isSwing; };
            auto it = std::upper_bound(gates.begin(), gates.end(), prevX, [](float x, Gate const& a) { return x < a.x; });
            auto const last = std::upper_bound(it, gates.end(), p.x, [](float x, Gate const& a) { return x < a.x; });
            if (it != last) {
                auto check = [&](Player const& q) {
                    if (!flies(q)) return;
                    float const half = playerRect(q).h * 0.5f;
                    bool missed = false;
                    // another gate next to this one will do as well
                    for (auto k = it; k != last; ++k) missed = missed || (k->hi - k->lo > 2.f * half + kSlack && q.y > k->roomLo && q.y < k->roomHi && !(q.y > k->lo && q.y < k->hi));
                    for (auto k = it; missed && k != gates.begin() && (k - 1)->x > prevX - 20.f; --k)
                        if (q.y > (k - 1)->lo && q.y < (k - 1)->hi) missed = false;
                    for (auto k = it; missed && k != gates.end() && k->x < p.x + 20.f; ++k)
                        if (q.y > k->lo && q.y < k->hi) missed = false;
                    if (missed) cost += opt.missedPortalCost;
                };
                check(g.p1);
                if (g.isDualMode) check(g.p2);
            }
            if (g.twoPlayerMode && g.isDualMode) {
                auto lane = std::upper_bound(lanePortals.begin(), lanePortals.end(), prevX,
                                             [](float x, LanePortal const& a) { return x < a.x; });
                for (; lane != lanePortals.end() && lane->x <= p.x; ++lane) {
                    auto away = [&](Player const& q) { return std::max({0.f, lane->yLo - q.y, q.y - lane->yHi}); };
                    if (std::min(away(g.p1), away(g.p2)) > kLane) continue;
                    bool taken = false;
                    bool active = false;
                    for (int m : lane->members) {
                        taken = taken || portalTakenBy(g, m);
                        active = active || !const_cast<Game&>(g).obj(m).disabled();
                    }
                    if (!active || taken) continue;
                    cost += opt.missedPortalCost * 2;
                    if (missedLane) *missedLane = lane->x;
                }
                // the lanes part long before the portal: a pull towards the next one that nobody is going for
                if (std::floor(p.x / kPullStep) != std::floor(prevX / kPullStep)) {
                    int pull = 0;
                    for (; lane != lanePortals.end() && lane->x <= p.x + kPullAhead; ++lane) {
                        float const away = std::min(std::max({0.f, lane->yLo - g.p1.y, g.p1.y - lane->yHi}),
                                                    std::max({0.f, lane->yLo - g.p2.y, g.p2.y - lane->yHi}));
                        if (away < (flies(g.p1) ? 45.f : 60.f) || away > kLane) continue;
                        if (lane->x - p.x < 0.f || portalTakenBy(g, lane->members[0]) ||
                            const_cast<Game&>(g).obj(lane->members[0]).disabled())
                            continue;
                        // on the ground a lane is chosen by one jump or flip, long before it matters
                        pull = std::max(pull, opt.missedPortalCost / (flies(g.p1) ? 50 : 5));
                    }
                    cost += pull;
                }
            }
            return cost;
        }

    }
}
