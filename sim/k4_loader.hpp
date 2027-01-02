// Pure-C++ Geometry Dash raw k4 level string decoder & World builder.
// Supports base64url -> gzip/zlib/raw-deflate -> GD header & object properties -> ap::sim::World.
// Zero external dependencies (works identically in native C++ and Emscripten WebAssembly).

#pragma once

#include "gd_obj_table.hpp"
#include "jsonl.hpp"
#include "triggers.hpp"
#include "world.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ap::sim {

    struct K4LoadResult {
        bool ok = false;
        std::string error;
        std::string warning;
        int objectCount = 0;
        int gameplayObjects = 0;
        int unsupportedObjects = 0;
    };

    namespace k4_detail {

        // Base64 / Base64url decode
        inline bool base64Decode(std::string_view in, std::vector<uint8_t>& out) {
            static constexpr int8_t kDec[256] = {
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,62,-1,63,
                52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
                -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
                15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,63,
                -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
                41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
                -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
            };
            out.clear();
            out.reserve((in.size() * 3) / 4 + 4);
            uint32_t acc = 0;
            int bits = 0;
            for (unsigned char c : in) {
                if (c == '=' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
                int8_t const v = kDec[c];
                if (v < 0) return false;
                acc = (acc << 6) | static_cast<uint32_t>(v);
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
                }
            }
            return !out.empty();
        }

        // Minimal pure-C++ RFC 1951 DEFLATE inflater (supports stored, fixed, and dynamic Huffman blocks)
        struct BitReader {
            uint8_t const* data = nullptr;
            size_t size = 0;
            size_t pos = 0;
            uint64_t buf = 0;
            int cnt = 0;

            inline void refillFast() noexcept {
                if (cnt < 56 && pos + 8 <= size) {
                    uint64_t w;
                    std::memcpy(&w, data + pos, 8);
                    size_t const adv = static_cast<size_t>((63 - cnt) >> 3);
                    w &= (1ULL << (adv << 3)) - 1ULL;
                    buf |= w << cnt;
                    pos += adv;
                    cnt += static_cast<int>(adv << 3);
                } else {
                    while (cnt <= 56 && pos < size) {
                        buf |= static_cast<uint64_t>(data[pos++]) << cnt;
                        cnt += 8;
                    }
                }
            }
            inline bool ensure(int n) noexcept {
                if (cnt < n) refillFast();
                return cnt >= n;
            }
            inline uint32_t readBits(int n) noexcept {
                if (n == 0) return 0;
                if (!ensure(n)) return 0;
                uint32_t const v = static_cast<uint32_t>(buf & ((1ULL << n) - 1ULL));
                buf >>= n;
                cnt -= n;
                return v;
            }
            inline void alignByte() noexcept {
                int const drop = cnt & 7;
                buf >>= drop;
                cnt -= drop;
            }
            inline bool readBytes(uint8_t* dst, size_t n) noexcept {
                alignByte();
                while (n > 0 && cnt >= 8) {
                    *dst++ = static_cast<uint8_t>(buf & 0xFFu);
                    buf >>= 8;
                    cnt -= 8;
                    --n;
                }
                if (pos + n > size) return false;
                if (n > 0) {
                    std::memcpy(dst, data + pos, n);
                    pos += n;
                }
                return true;
            }
        };

        // Two-level bit-reversed Huffman lookup table (10-bit primary + subtables for lengths 11..15).
        // Entry layout:
        //   leaf:     (len & 0xF) | (sym << 16)
        //   subtable: (subBits & 0xF) | 0x8000u | (subOffset << 16)
        //   invalid:  0
        struct HuffTable {
            static constexpr int kMaxBits = 15;
            static constexpr int kPrimaryBits = 10;
            static constexpr uint32_t kPrimaryMask = (1u << kPrimaryBits) - 1u;
            static constexpr uint32_t kSubFlag = 0x8000u;

            std::vector<uint32_t> table;

            static inline uint32_t bitReverse(uint32_t code, int len) noexcept {
                uint32_t r = 0;
                for (int i = 0; i < len; ++i) {
                    r = (r << 1) | (code & 1u);
                    code >>= 1;
                }
                return r;
            }

            bool build(uint8_t const* lens, int n) {
                std::array<int, kMaxBits + 1> count{};
                int maxLen = 0;
                for (int i = 0; i < n; ++i) {
                    if (lens[i] > kMaxBits) return false;
                    if (lens[i] > 0) {
                        ++count[lens[i]];
                        if (lens[i] > maxLen) maxLen = lens[i];
                    }
                }
                table.assign(1u << kPrimaryBits, 0u);
                if (maxLen == 0) return true;

                std::array<uint32_t, kMaxBits + 1> nextCode{};
                uint32_t code = 0;
                for (int b = 1; b <= kMaxBits; ++b) {
                    code = (code + static_cast<uint32_t>(count[b - 1])) << 1;
                    nextCode[b] = code;
                }
                // Check over-subscribed table
                int left = 1;
                for (int b = 1; b <= kMaxBits; ++b) {
                    left = (left << 1) - count[b];
                    if (left < 0) return false;
                }

                // Assign canonical codes and track longest code per primary prefix
                std::array<uint8_t, 1u << kPrimaryBits> subLen{};
                std::vector<uint32_t> symCode(static_cast<size_t>(n), 0);
                for (int i = 0; i < n; ++i) {
                    int const len = lens[i];
                    if (len == 0) continue;
                    uint32_t const c = nextCode[len]++;
                    uint32_t const rev = bitReverse(c, len);
                    symCode[static_cast<size_t>(i)] = rev;
                    if (len <= kPrimaryBits) {
                        uint32_t const entry = static_cast<uint32_t>(len) | (static_cast<uint32_t>(i) << 16);
                        uint32_t const step = 1u << len;
                        for (uint32_t idx = rev; idx < (1u << kPrimaryBits); idx += step) {
                            table[idx] = entry;
                        }
                    } else {
                        uint32_t const pfx = rev & kPrimaryMask;
                        uint8_t const need = static_cast<uint8_t>(len - kPrimaryBits);
                        if (need > subLen[pfx]) subLen[pfx] = need;
                    }
                }
                // Allocate subtables for prefixes that overflow kPrimaryBits
                for (uint32_t pfx = 0; pfx < (1u << kPrimaryBits); ++pfx) {
                    if (subLen[pfx] == 0) continue;
                    uint32_t const off = static_cast<uint32_t>(table.size());
                    uint32_t const sz = 1u << subLen[pfx];
                    table[pfx] = static_cast<uint32_t>(subLen[pfx]) | kSubFlag | (off << 16);
                    table.resize(off + sz, 0u);
                }
                // Populate subtable entries
                for (int i = 0; i < n; ++i) {
                    int const len = lens[i];
                    if (len <= kPrimaryBits) continue;
                    uint32_t const rev = symCode[static_cast<size_t>(i)];
                    uint32_t const pfx = rev & kPrimaryMask;
                    uint32_t const pEntry = table[pfx];
                    int const sb = static_cast<int>(pEntry & 0xFu);
                    uint32_t const off = pEntry >> 16;
                    uint32_t const subSize = 1u << sb;
                    uint32_t const subIdx0 = rev >> kPrimaryBits;
                    uint32_t const step = 1u << (len - kPrimaryBits);
                    uint32_t const entry = static_cast<uint32_t>(len) | (static_cast<uint32_t>(i) << 16);
                    for (uint32_t s = subIdx0; s < subSize; s += step) {
                        table[off + s] = entry;
                    }
                }
                return true;
            }

            // Fast decode when br already holds at least 15 bits (no bounds/refill checks inside).
            inline int decodeFast(BitReader& br) const noexcept {
                uint32_t e = table[br.buf & kPrimaryMask];
                if (e & kSubFlag) {
                    int const sb = static_cast<int>(e & 0xFu);
                    uint32_t const off = e >> 16;
                    e = table[off + ((br.buf >> kPrimaryBits) & ((1u << sb) - 1u))];
                }
                if (e == 0) return -1;
                int const len = static_cast<int>(e & 0xFu);
                br.buf >>= len;
                br.cnt -= len;
                return static_cast<int>(e >> 16);
            }

            // Safe decode near end-of-input where fewer than 15 bits may remain.
            inline int decodeSafe(BitReader& br) const noexcept {
                br.refillFast();
                uint32_t e = table[br.buf & kPrimaryMask];
                if (e & kSubFlag) {
                    int const sb = static_cast<int>(e & 0xFu);
                    uint32_t const off = e >> 16;
                    e = table[off + ((br.buf >> kPrimaryBits) & ((1u << sb) - 1u))];
                }
                if (e == 0) return -1;
                int const len = static_cast<int>(e & 0xFu);
                if (br.cnt < len) return -1;
                br.buf >>= len;
                br.cnt -= len;
                return static_cast<int>(e >> 16);
            }
        };

        inline bool inflateRaw(uint8_t const* src, size_t srcLen, std::string& out, std::string* err, size_t maxOut,
                               size_t sizeHint = 0) {
            static constexpr int kLenBase[29] = {
                3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
            };
            static constexpr int kLenExt[29] = {
                0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
            };
            static constexpr int kDistBase[30] = {
                1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
                1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
            };
            static constexpr int kDistExt[30] = {
                0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
            };
            static constexpr int kCodeLenOrder[19] = {
                16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
            };

            BitReader br{src, srcLen, 0, 0, 0};
            size_t initCap = std::min<size_t>(std::max<size_t>(srcLen * 4, 4096), 32u * 1024u * 1024u);
            if (sizeHint > 0) {
                size_t const maxHint = std::min<size_t>(maxOut, std::max<size_t>(srcLen * 24, 64u * 1024u * 1024u));
                if (sizeHint <= maxHint) initCap = sizeHint + 512;  // no growth on the way to an honest size
            }
            if (initCap > maxOut) initCap = maxOut;
            out.resize(initCap);
            size_t outPos = 0;

            auto ensureOut = [&](size_t need) -> bool {
                if (outPos + need <= out.size()) return true;
                if (outPos + need > maxOut) {
                    if (err) *err = "level data exceeds maximum decompressed size";
                    return false;
                }
                size_t newCap = out.size() ? out.size() * 2 : 4096;
                while (newCap < outPos + need) newCap = (newCap > maxOut / 2) ? maxOut : newCap * 2;
                if (newCap > maxOut) newCap = maxOut;
                out.resize(newCap);
                return true;
            };

            HuffTable litFixed, distFixed;
            bool fixedBuilt = false;

            while (true) {
                if (!br.ensure(3)) {
                    if (err) *err = "truncated deflate block header";
                    return false;
                }
                uint32_t const bfinal = br.readBits(1);
                uint32_t const btype = br.readBits(2);
                if (btype == 0) {
                    uint8_t hdr[4];
                    if (!br.readBytes(hdr, 4)) {
                        if (err) *err = "truncated stored deflate block";
                        return false;
                    }
                    uint16_t const len = static_cast<uint16_t>(hdr[0] | (hdr[1] << 8));
                    uint16_t const nlen = static_cast<uint16_t>(hdr[2] | (hdr[3] << 8));
                    if (static_cast<uint16_t>(~len) != nlen) {
                        if (err) *err = "invalid stored deflate block length";
                        return false;
                    }
                    if (!ensureOut(len)) return false;
                    if (!br.readBytes(reinterpret_cast<uint8_t*>(out.data() + outPos), len)) {
                        if (err) *err = "truncated stored deflate payload";
                        return false;
                    }
                    outPos += len;
                } else if (btype == 1 || btype == 2) {
                    HuffTable litDyn, distDyn;
                    HuffTable const* litTab = nullptr;
                    HuffTable const* distTab = nullptr;
                    if (btype == 1) {
                        if (!fixedBuilt) {
                            uint8_t ll[288], dl[32];
                            for (int i = 0; i <= 143; ++i) ll[i] = 8;
                            for (int i = 144; i <= 255; ++i) ll[i] = 9;
                            for (int i = 256; i <= 279; ++i) ll[i] = 7;
                            for (int i = 280; i <= 287; ++i) ll[i] = 8;
                            for (int i = 0; i < 32; ++i) dl[i] = 5;
                            litFixed.build(ll, 288);
                            distFixed.build(dl, 32);
                            fixedBuilt = true;
                        }
                        litTab = &litFixed;
                        distTab = &distFixed;
                    } else {
                        int const hlit = static_cast<int>(br.readBits(5)) + 257;
                        int const hdist = static_cast<int>(br.readBits(5)) + 1;
                        int const hclen = static_cast<int>(br.readBits(4)) + 4;
                        if (hlit > 286 || hdist > 30) {
                            if (err) *err = "invalid dynamic Huffman header";
                            return false;
                        }
                        uint8_t clLens[19]{};
                        for (int i = 0; i < hclen; ++i) clLens[kCodeLenOrder[i]] = static_cast<uint8_t>(br.readBits(3));
                        HuffTable clTab;
                        if (!clTab.build(clLens, 19)) {
                            if (err) *err = "invalid code-length Huffman table";
                            return false;
                        }
                        uint8_t allLens[320]{};
                        int const total = hlit + hdist;
                        int idx = 0;
                        while (idx < total) {
                            int const sym = clTab.decodeSafe(br);
                            if (sym < 0) {
                                if (err) *err = "invalid code-length symbol";
                                return false;
                            }
                            if (sym < 16) {
                                allLens[idx++] = static_cast<uint8_t>(sym);
                            } else if (sym == 16) {
                                if (idx == 0) return false;
                                int const rep = static_cast<int>(br.readBits(2)) + 3;
                                uint8_t const prev = allLens[idx - 1];
                                if (idx + rep > total) return false;
                                for (int k = 0; k < rep; ++k) allLens[idx++] = prev;
                            } else if (sym == 17) {
                                int const rep = static_cast<int>(br.readBits(3)) + 3;
                                if (idx + rep > total) return false;
                                for (int k = 0; k < rep; ++k) allLens[idx++] = 0;
                            } else if (sym == 18) {
                                int const rep = static_cast<int>(br.readBits(7)) + 11;
                                if (idx + rep > total) return false;
                                for (int k = 0; k < rep; ++k) allLens[idx++] = 0;
                            } else {
                                return false;
                            }
                        }
                        if (!litDyn.build(allLens, hlit) || !distDyn.build(allLens + hlit, hdist)) {
                            if (err) *err = "invalid dynamic Huffman tables";
                            return false;
                        }
                        litTab = &litDyn;
                        distTab = &distDyn;
                    }

                    // Hot loop: refill 64-bit buffer once per lit/match when safely inside input & output buffers.
                    size_t const srcFastEnd = srcLen >= 16 ? (srcLen - 16) : 0;
                    // one round writes at most 1 literal + 258 match bytes + 7 of overshoot
                    static constexpr size_t kRoom = 267;
                    while (br.pos < srcFastEnd) {
                        if (out.size() - outPos < kRoom) {
                            if (maxOut - outPos < kRoom) break;  // at the size limit: the checked loop decides
                            if (!ensureOut(kRoom)) return false;
                        }
                        char* const base = out.data();
                        char* dst = base + outPos;
                        char* const dstFastEnd = base + out.size() - (kRoom - 1);

                        while (br.pos < srcFastEnd && dst < dstFastEnd) {
                            br.refillFast();
                            int sym = litTab->decodeFast(br);
                            if (sym < 0) {
                                if (err) *err = "corrupt deflate symbol";
                                return false;
                            }
                            if (sym < 256) {
                                *dst++ = static_cast<char>(sym);
                                // Decode a second symbol immediately while >=20 bits remain (lit len <= 15 + lex <= 5).
                                if (br.cnt >= 20) {
                                    int const sym2 = litTab->decodeFast(br);
                                    if (sym2 < 0) {
                                        if (err) *err = "corrupt deflate symbol";
                                        return false;
                                    }
                                    if (sym2 < 256) {
                                        *dst++ = static_cast<char>(sym2);
                                        continue;
                                    }
                                    sym = sym2;
                                } else {
                                    continue;
                                }
                            }
                            if (sym == 256) {
                                outPos = static_cast<size_t>(dst - base);
                                goto block_done_pos;
                            }
                            int const li = sym - 257;
                            if (li < 0 || li >= 29) {
                                if (err) *err = "invalid length symbol";
                                return false;
                            }
                            int const lex = kLenExt[li];
                            int const len = kLenBase[li] + static_cast<int>(br.buf & ((1ULL << lex) - 1ULL));
                            br.buf >>= lex;
                            br.cnt -= lex;
                            if (br.cnt < 28) br.refillFast();
                            int const di = distTab->decodeFast(br);
                            if (di < 0 || di >= 30) {
                                if (err) *err = "invalid distance symbol";
                                return false;
                            }
                            int const dex = kDistExt[di];
                            int const dist = kDistBase[di] + static_cast<int>(br.buf & ((1ULL << dex) - 1ULL));
                            br.buf >>= dex;
                            br.cnt -= dex;
                            if (dist <= 0 || static_cast<size_t>(dist) > static_cast<size_t>(dst - base)) {
                                if (err) *err = "invalid back-reference distance";
                                return false;
                            }
                            char const* copySrc = dst - dist;
                            if (dist >= 8) {
                                int k = 0;
                                for (; k + 8 <= len; k += 8) std::memcpy(dst + k, copySrc + k, 8);
                                if (k < len) std::memcpy(dst + k, copySrc + k, 8);
                            } else if (dist == 1) {
                                std::memset(dst, copySrc[0], static_cast<size_t>(len));
                            } else {
                                for (int k = 0; k < len; ++k) dst[k] = copySrc[k];
                            }
                            dst += len;
                        }
                        outPos = static_cast<size_t>(dst - base);
                    }

                    // Safe tail loop (near end of input or end of output buffer)
                    while (true) {
                        int const sym = litTab->decodeSafe(br);
                        if (sym < 0) {
                            if (err) *err = "corrupt deflate symbol";
                            return false;
                        }
                        if (sym < 256) {
                            if (!ensureOut(1)) return false;
                            out[outPos++] = static_cast<char>(sym);
                        } else if (sym == 256) {
                            goto block_done_pos;
                        } else {
                            int const li = sym - 257;
                            if (li < 0 || li >= 29) {
                                if (err) *err = "invalid length symbol";
                                return false;
                            }
                            int const len = kLenBase[li] + static_cast<int>(br.readBits(kLenExt[li]));
                            int const di = distTab->decodeSafe(br);
                            if (di < 0 || di >= 30) {
                                if (err) *err = "invalid distance symbol";
                                return false;
                            }
                            int const dist = kDistBase[di] + static_cast<int>(br.readBits(kDistExt[di]));
                            if (dist <= 0 || static_cast<size_t>(dist) > outPos) {
                                if (err) *err = "invalid back-reference distance";
                                return false;
                            }
                            if (!ensureOut(static_cast<size_t>(len))) return false;
                            char* d = out.data() + outPos;
                            char const* s = d - dist;
                            if (dist >= len) {
                                std::memcpy(d, s, static_cast<size_t>(len));
                            } else if (dist == 1) {
                                std::memset(d, s[0], static_cast<size_t>(len));
                            } else {
                                for (int k = 0; k < len; ++k) d[k] = s[k];
                            }
                            outPos += static_cast<size_t>(len);
                        }
                    }
                block_done_pos:;
                } else {
                    if (err) *err = "reserved deflate block type";
                    return false;
                }
                if (bfinal) break;
            }
            out.resize(outPos);
            return true;
        }

        // Decompresses gzip (1F 8B) or zlib (78 ..) or raw deflate
        inline bool decompressBytes(std::vector<uint8_t> const& raw, std::string& out, std::string* err, size_t maxOut = 128u * 1024u * 1024u) {
            if (raw.size() >= 10 && raw[0] == 0x1F && raw[1] == 0x8B && raw[2] == 0x08) {
                uint8_t const flg = raw[3];
                size_t p = 10;
                if (flg & 0x04u) {
                    if (p + 2 > raw.size()) return false;
                    uint16_t const xlen = static_cast<uint16_t>(raw[p] | (raw[p + 1] << 8));
                    p += 2 + xlen;
                }
                if (flg & 0x08u) {
                    while (p < raw.size() && raw[p] != 0) ++p;
                    ++p;
                }
                if (flg & 0x10u) {
                    while (p < raw.size() && raw[p] != 0) ++p;
                    ++p;
                }
                if (flg & 0x02u) p += 2;
                if (p >= raw.size()) {
                    if (err) *err = "truncated gzip header";
                    return false;
                }
                size_t sizeHint = 0;
                if (raw.size() >= p + 8) {
                    uint8_t const* tr = raw.data() + raw.size() - 4;
                    sizeHint = static_cast<size_t>(tr[0]) | (static_cast<size_t>(tr[1]) << 8) |
                               (static_cast<size_t>(tr[2]) << 16) | (static_cast<size_t>(tr[3]) << 24);
                }
                size_t const payloadLen = raw.size() >= p + 8 ? (raw.size() - p - 8) : (raw.size() - p);
                return inflateRaw(raw.data() + p, payloadLen, out, err, maxOut, sizeHint);
            }
            if (raw.size() >= 6 && (raw[0] & 0x0Fu) == 8 && ((static_cast<uint16_t>(raw[0]) << 8) | raw[1]) % 31 == 0) {
                size_t p = 2;
                if (raw[1] & 0x20u) p += 4;
                if (p >= raw.size()) {
                    if (err) *err = "truncated zlib header";
                    return false;
                }
                return inflateRaw(raw.data() + p, raw.size() - p, out, err, maxOut);
            }
            return inflateRaw(raw.data(), raw.size(), out, err, maxOut);
        }

        // Accepts either raw base64url(gzip(levelstring)) OR already-decompressed GD levelstring
        inline bool decodeK4String(std::string_view k4, std::string& out, std::string* err) {
            while (!k4.empty() && (k4.front() == ' ' || k4.front() == '\r' || k4.front() == '\n' || k4.front() == '\t'))
                k4.remove_prefix(1);
            while (!k4.empty() && (k4.back() == ' ' || k4.back() == '\r' || k4.back() == '\n' || k4.back() == '\t'))
                k4.remove_suffix(1);
            if (k4.empty()) {
                if (err) *err = "empty k4 level string";
                return false;
            }
            if (k4.find(';') != std::string_view::npos && k4.find(',') != std::string_view::npos) {
                out.assign(k4.data(), k4.size());
                return true;
            }
            std::vector<uint8_t> bytes;
            if (!base64Decode(k4, bytes)) {
                if (err) *err = "invalid base64 in k4 level string";
                return false;
            }
            return decompressBytes(bytes, out, err);
        }

        inline int parseIntFast(std::string_view s, int def = 0) {
            if (s.empty()) return def;
            size_t i = 0;
            while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
            bool neg = false;
            if (i < s.size() && (s[i] == '-' || s[i] == '+')) {
                neg = (s[i] == '-');
                ++i;
            }
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return def;
            int v = 0;
            for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) v = v * 10 + (s[i] - '0');
            return neg ? -v : v;
        }

        inline double parseDoubleFast(std::string_view s, double def = 0.0) {
            if (s.empty()) return def;
            char buf[64];
            if (s.size() < sizeof(buf)) {
                std::memcpy(buf, s.data(), s.size());
                buf[s.size()] = '\0';
                char* endp = nullptr;
                double const v = std::strtod(buf, &endp);
                return endp != buf ? v : def;
            }
            std::string tmp(s);
            char* endp = nullptr;
            double const v = std::strtod(tmp.c_str(), &endp);
            return endp != tmp.c_str() ? v : def;
        }

        inline void computeInitialGeom(Obj& o, float baseBoxX, float baseBoxY) {
            // Exact GD slope direction & uphill lookup table (matches sim/collision2.cpp::GObj::slopeDir)
            if (o.type == Slope) {
                int angle = static_cast<int>(std::lround(o.rot)) % 360;
                if (angle < 0) angle += 360;
                if (angle % 90 == 0) {
                    static constexpr int kTab[2][2][4] = {{{0, 4, 3, 5}, {1, 7, 2, 6}}, {{2, 6, 1, 7}, {3, 5, 0, 4}}};
                    o.slopeDir = kTab[o.flipX ? 1 : 0][o.flipY ? 1 : 0][angle / 90];
                    o.slopeUphill = (o.slopeDir == 0 || o.slopeDir == 3 || o.slopeDir == 6 || o.slopeDir == 7) ? 1 : 0;
                }
            }

            // width and height swap only at exactly 90 or 270 degrees: the game does not reduce larger angles (-450 does not swap)
            float const absRot = std::fabs(o.rot);
            o.rotationAligned = (absRot == 90.f || absRot == 270.f) ? 1 : 0;

            // a negative scale leaves an unrotated hitbox with no size, with or without the level's "fix negative scale" option
            float const effSX = o.scaleX;
            float const effSY = o.scaleY;

            // Transform base hitbox offset by flip, scale, and rotation (GD +rot is clockwise)
            if (baseBoxX != 0.f || baseBoxY != 0.f) {
                float const bx = baseBoxX * std::fabs(o.scaleX) * (o.flipX ? -1.f : 1.f);
                float const by = baseBoxY * std::fabs(o.scaleY) * (o.flipY ? -1.f : 1.f);
                // the x axis turns with rotation Y, the y axis with rotation X
                float const radX = -o.rotY * 0.017453292f;
                float const radY = -o.rotX * 0.017453292f;
                o.boxOffX = bx * std::cos(radX) - by * std::sin(radY);
                o.boxOffY = bx * std::sin(radX) + by * std::cos(radY);
            }

            float w = effSX * o.width * o.sws;
            float h = effSY * o.height * o.shs;
            if (o.rotationAligned) std::swap(w, h);
            bool const degenerate = (w <= 0.f || h <= 0.f);
            float const rx = static_cast<float>(o.posX) + o.boxOffX - w * 0.5f;
            float const ry = static_cast<float>(o.posY) + o.boxOffY - h * 0.5f;
            if (w < 0.f) w = 0.f;
            if (h < 0.f) h = 0.f;
            o.rect = Rect{rx, ry, w, h};

            // Compute OBB if object is rotated off 90-degree axes or uses outer OBB
            // the game looks at the whole degrees only: 90.9 still counts as straight
            bool const offAxis = static_cast<int>(o.rot) % 90 != 0;
            bool const hasOuter = (o.useOuterOb || offAxis) && o.radius <= 0.f;
            if (degenerate && !(hasOuter && offAxis)) {
                o.useOuterOb = 0;
                o.hasObb = 0;
            } else if (hasOuter) {
                o.useOuterOb = 1;
                float const rad = -o.rot * 0.017453292f;
                float const sn = std::sin(rad);
                float const cs = std::cos(rad);
                float const hw = (o.sws * o.width * effSX) * 0.5f;
                float const hh = (o.shs * o.height * effSY) * 0.5f;
                float const wx = cs * hw, wy = sn * hw;
                float const hx = -sn * hh, hy = cs * hh;
                float const cx = static_cast<float>(o.posX) + o.boxOffX;
                float const cy = static_cast<float>(o.posY) + o.boxOffY;
                o.obb[0] = cx - wx - hx; o.obb[1] = cy - wy - hy;
                o.obb[2] = cx + wx - hx; o.obb[3] = cy + wy - hy;
                o.obb[4] = cx + wx + hx; o.obb[5] = cy + wy + hy;
                o.obb[6] = cx - wx + hx; o.obb[7] = cy - wy + hy;
                o.hasObb = 1;
                // GD's getObjectRect() for rotated objects returns the axis-aligned bounding box of the OBB
                float minX = o.obb[0], maxX = o.obb[0], minY = o.obb[1], maxY = o.obb[1];
                for (int c = 1; c < 4; ++c) {
                    minX = std::min(minX, o.obb[c * 2]);
                    maxX = std::max(maxX, o.obb[c * 2]);
                    minY = std::min(minY, o.obb[c * 2 + 1]);
                    maxY = std::max(maxY, o.obb[c * 2 + 1]);
                }
                o.rect = Rect{minX, minY, maxX - minX, maxY - minY};
            }
        }

    }  // namespace k4_detail

    // Loads a raw GD k4 level string (URL-safe base64 gzip/zlib or plain text) + optional metadata JSON
    // into an ap::sim::World ready for exact physics/trigger simulation & rendering.
    inline K4LoadResult loadLevelFromK4(std::string_view k4String, std::string_view metaJson, World& w) {
        using namespace k4_detail;
        K4LoadResult res;
        w = World{};
        w.gdVersion = 22091;
        w.winW = 569.f;
        w.winH = 320.f;
        w.groundP1 = 270.f;
        w.groundShip = 270.f;
        w.minPortalY = 90.f;
        w.maxPortalY = 90.f;
        w.maxGameplayY = 2790.f;
        w.hasEndPortal = true;
        w.hasTriggerData = true;
        w.areaParExported = true;
        w.moveOptExported = true;
        w.enterExported = true;
        w.enable22 = false;
        w.startX = 0.f;
        w.startY = 105.f;

        // Parse optional metadata JSON: { levelId, version, name, length, twoPlayer }
        double metaLength = 0.0;
        if (!metaJson.empty()) {
            ap::jsonl::Value mv;
            if (ap::jsonl::Parser(metaJson).parse(mv) && mv.kind == ap::jsonl::Value::Object) {
                if (auto const* v = mv.get("name"); v && v->kind == ap::jsonl::Value::String && !v->str.empty())
                    w.levelName = v->str;
                if (auto const* v = mv.get("levelId"); v && v->kind == ap::jsonl::Value::Number)
                    w.levelId = static_cast<int>(v->num);
                if (auto const* v = mv.get("length"); v && v->kind == ap::jsonl::Value::Number && v->num > 0.0)
                    metaLength = v->num;
                if (auto const* v = mv.get("twoPlayer"); v && v->kind == ap::jsonl::Value::Bool && v->b)
                    w.twoPlayer = true;
            }
        }
        if (w.levelName.empty()) w.levelName = "LEVEL";

        std::string plain;
        if (!decodeK4String(k4String, plain, &res.error)) {
            res.ok = false;
            return res;
        }

        // 1. Parse level header (everything before the first ';')
        size_t const firstSemi = plain.find(';');
        std::string_view const hdrView = (firstSemi == std::string_view::npos)
                                             ? std::string_view(plain)
                                             : std::string_view(plain.data(), firstSemi);
        {
            size_t p = 0;
            auto nextTok = [&](std::string_view& out) {
                if (p > hdrView.size()) return false;
                size_t c = hdrView.find(',', p);
                if (c == std::string_view::npos) c = hdrView.size();
                out = hdrView.substr(p, c - p);
                p = c + 1;
                return true;
            };
            std::string_view k, v;
            while (nextTok(k) && nextTok(v)) {
                if (k.size() < 3 || k[0] != 'k' || k[1] != 'A') continue;
                int const ka = parseIntFast(k.substr(2), -1);
                int const iv = parseIntFast(v, 0);
                switch (ka) {
                    case 2: w.startMode = iv; break;
                    case 3: w.startMini = (iv != 0); break;
                    case 4: w.startSpeed = iv; break;
                    case 8: w.startDual = (iv != 0); break;
                    case 10: w.twoPlayer = (iv != 0); break;
                    case 11: w.startFlipped = (iv != 0); break;
                    case 20: w.startReverse = (iv != 0); break;
                    case 21: w.startFreeMode = (iv != 0); break;
                    case 22: w.platformer = (iv != 0); break;
                    case 23: w.camClampA = (iv != 0); break;
                    case 24: w.camClampB = (iv != 0); break;
                    case 27: w.allowMultiRotation = (iv != 0); break;
                    case 28: w.startMirror = (iv != 0); break;
                    case 29: w.rotateGameplay = (iv != 0); break;
                    case 31: w.enablePlayerSqueeze = (iv != 0); break;
                    case 32: w.fixGravityBug = (iv != 0); break;
                    case 33: w.fixNegativeScale = (iv != 0); break;
                    case 34: w.fixRobotJump = (iv != 0); break;
                    case 36: w.spawnGroup = iv; break;
                    case 37: w.ySection = (iv != 0); break;
                    case 38: w.sortGroups = (iv != 0); break;
                    case 39: w.fixRadiusCollision = (iv != 0); break;
                    case 40: w.enable22 = (iv != 0); break;
                    case 41: w.allowStaticRotate = (iv != 0); break;
                    case 42: w.reverseSync = (iv != 0); break;
                    case 48: w.enableImpulseFix = (iv != 0); break;
                    case 45: w.decreaseBoostSlide = (iv != 0); break;
                    default: break;
                }
            }
            if (w.platformer) w.ySection = true;
            w.camUnk322a = true;  // on in every level the game exported
        }

        // 2. Parse object records after the first ';'
        int nextUid = 12;
        float maxObjX = 0.f;
        float maxObjY = 0.f;
        std::vector<int> unknownSample;
        std::vector<std::pair<int, int>> groupParents;  // (group, objIdx)
        std::vector<int> blueTpIndices;
        std::vector<int> orangeTpIndices;

        size_t pos = firstSemi;
        while (pos != std::string_view::npos && pos + 1 < plain.size()) {
            size_t const end = plain.find(';', pos + 1);
            std::string_view const objStr = std::string_view(plain).substr(
                pos + 1, end == std::string_view::npos ? std::string_view::npos : end - pos - 1);
            pos = end;
            if (objStr.empty()) continue;

            // Quick scan for key 1 (object ID), key 2 (x), key 3 (y), and whether it has groups/parent roles
            int oid = -1;
            double ox = 0.0, oy = 0.0;
            bool haveX = false;
            bool maybeGrouped = false;
            {
                size_t i = 0;
                while (i < objStr.size()) {
                    size_t const c1 = objStr.find(',', i);
                    if (c1 == std::string_view::npos) break;
                    size_t c2 = objStr.find(',', c1 + 1);
                    if (c2 == std::string_view::npos) c2 = objStr.size();
                    std::string_view const fk = objStr.substr(i, c1 - i);
                    std::string_view const fv = objStr.substr(c1 + 1, c2 - c1 - 1);
                    if (fk == "1") oid = parseIntFast(fv, -1);
                    else if (fk == "2") { ox = parseDoubleFast(fv, 0.0); haveX = true; }
                    else if (fk == "3") oy = parseDoubleFast(fv, 0.0);
                    else if (fk == "57" || fk == "34" || fk == "274" || fk == "279") maybeGrouped = true;
                    i = c2 + 1;
                }
            }
            if (oid <= 0) continue;
            ++res.objectCount;
            if (haveX && static_cast<float>(ox) > maxObjX) maxObjX = static_cast<float>(ox);
            if (static_cast<float>(oy + 90.0) > maxObjY) maxObjY = static_cast<float>(oy + 90.0);

            // Editor StartPos object (id 31): not an active gameplay object from tick 0
            if (oid == 31) continue;

            static constexpr GdObjSpec kDecoSpec{0, Decoration, 0, 0, 0, 0u, 30.f, 30.f, 30.f, 30.f, 1.f, 1.f, 0.f, 0.f, 0.f};
            GdObjSpec const* spec = findGdObjSpec(oid);
            if (!spec) {
                if (isKnownGdDeco(oid)) {
                    if (!maybeGrouped) {
                        ++w.skippedDeco;
                        continue;
                    }
                    // Keep grouped/parent decoration objects (e.g. id=1764 rotation centers, move/teleport targets)
                    spec = &kDecoSpec;
                } else {
                    ++res.unsupportedObjects;
                    if (unknownSample.size() < 8 &&
                        std::find(unknownSample.begin(), unknownSample.end(), oid) == unknownSample.end()) {
                        unknownSample.push_back(oid);
                    }
                    continue;
                }
            }

            // Skip pure-decoration entries that have no groups/triggers
            Obj o;
            o.uid = nextUid++;
            o.id = oid;
            o.type = spec->type;
            o.cls = spec->cls;
            o.width = spec->w;
            o.height = spec->h;
            o.texW = spec->cw;
            o.texH = spec->ch;
            o.sws = spec->sws;
            o.shs = spec->shs;
            o.radius = spec->radius;
            o.slopeDir = spec->slopeDir;
            o.extendedCollision = (spec->flags >> 1) & 1u;
            o.trigger = (spec->flags >> 2) & 1u;
            o.passable = (spec->flags >> 3) & 1u;
            o.decoration = (spec->flags >> 5) & 1u;
            o.gripSlope = (spec->flags >> 7) & 1u;
            o.slopeHazard = (spec->flags >> 9) & 1u;
            o.iceBlock = (spec->flags >> 19) & 1u;
            o.useOuterOb = (spec->flags >> 27) & 1u;

            // Default EffectGameObject trigger params (matching GD's k4 key 10 default: 0, except Random trigger 1912 chance = 50)
            if (o.cls == 1) {
                auto& ot = w.trigMut(o);
                ot.duration = (oid == 1912) ? 50.f : 0.f;
                ot.easingRate = 2.f;
                ot.moveModX = 1.f;
                ot.moveModY = 1.f;
                ot.followXMod = 1.f;
                ot.followYMod = 1.f;
                ot.fySpeed = 1.f;
                ot.zoom = 1.f;
                ot.timeWarpMod = 1.f;
                ot.gravityValue = 1.f;
                ot.camFlags = 4;
                if (o.type == DashRing || o.type == GravityDashRing) ot.dashSpeed = 1.f;
            }

            // orbs, speed portals and the blue teleport portal react to touch even in old levels that leave key 11 out
            switch (oid) {
                case 36: case 84: case 141: case 1022: case 1330: case 1333: case 1594: case 1704: case 1751: case 3004: case 3027:
                case 200: case 201: case 202: case 203: case 1334: case 747: o.touchTriggered = 1; break;
                default: break;
            }

            bool const isTeleportObj = (oid == 747 || oid == 749 || oid == 2902 || oid == 3022 || oid == 3027 || oid == 2064);

            bool const isForceBlock = (oid == 2069 || oid == 3645);
            bool const isDash = (o.type == DashRing || o.type == GravityDashRing);
            bool const isRotateGameplay = (oid == ObjId::RotateGameplayTrigger);
            if (isRotateGameplay) w.trigMut(o).rgFlags = 64;
            if (oid == 1811 || oid == 1611) w.trigMut(o).countMult = 1.f;
            if (oid == 1346) o.aimExt = true;

            float rawScale = 1.f;
            bool hasScaleX = false, hasScaleY = false;
            bool hasRot = false, hasRotX = false, hasRotY = false;
            bool hasGroups = false;
            std::vector<int> localRemap;
            std::vector<int> localParentGroups;

            size_t i = 0;
            while (i < objStr.size()) {
                size_t const c1 = objStr.find(',', i);
                if (c1 == std::string_view::npos) break;
                size_t c2 = objStr.find(',', c1 + 1);
                if (c2 == std::string_view::npos) c2 = objStr.size();
                int const k = parseIntFast(objStr.substr(i, c1 - i), -1);
                std::string_view const fv = objStr.substr(c1 + 1, c2 - c1 - 1);
                i = c2 + 1;
                if (k < 0) continue;

                switch (k) {
                    case 2: o.posX = static_cast<float>(parseDoubleFast(fv, 0.0)); o.x = static_cast<float>(o.posX); break;
                    case 3: o.posY = static_cast<float>(parseDoubleFast(fv, 0.0)) + 90.f; o.y = static_cast<float>(o.posY); break;
                    case 4: o.flipX = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 5: o.flipY = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 6: o.rot = static_cast<float>(parseDoubleFast(fv, 0.0)); hasRot = true; break;
                    case 10: if (o.cls == 1) w.trigMut(o).duration = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 11: o.touchTriggered = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 13: o.activated = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 28: if (o.cls == 1) w.trigMut(o).mvX = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 29: if (o.cls == 1) w.trigMut(o).mvY = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 30: if (o.cls == 1) w.trigMut(o).easing = parseIntFast(fv); break;
                    case 32: rawScale = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 34: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_GroupParent; break;
                    case 51: if (o.cls == 1) w.trigMut(o).targetGroup = parseIntFast(fv); break;
                    case 54: w.trigMut(o).tpYOffset = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 55: if (isTeleportObj) o.tpEase = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 56: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_ActivateGroup; break;
                    case 57: {
                        size_t gp = 0;
                        while (gp < fv.size()) {
                            size_t dot = fv.find('.', gp);
                            if (dot == std::string_view::npos) dot = fv.size();
                            int const gid = parseIntFast(fv.substr(gp, dot - gp), 0);
                            if (gid > 0 && gid <= 9999) {
                                w.addGroup(o, static_cast<short>(gid));
                                hasGroups = true;
                            }
                            gp = dot + 1;
                        }
                        break;
                    }
                    case 58: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_LockPX; break;
                    case 59: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_LockPY; break;
                    case 62: o.spawnTriggered = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 63: if (o.cls == 1) w.trigMut(o).spawnDelay = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 67: o.ignoreEnter = (parseIntFast(fv) != 0); break;
                    case 68: if (o.cls == 1) w.trigMut(o).rotDeg = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 69: if (o.cls == 1) w.trigMut(o).times360 = parseIntFast(fv); break;
                    case 70: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_LockObjRot; break;
                    case 71: if (o.cls == 1) w.trigMut(o).centerGroup = parseIntFast(fv); break;
                    case 72: if (o.cls == 1) w.trigMut(o).followXMod = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 73: if (o.cls == 1) w.trigMut(o).followYMod = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 77: if (o.cls == 1) w.trigMut(o).count = parseIntFast(fv); break;
                    case 80: if (o.cls == 1) w.trigMut(o).itemID = parseIntFast(fv); break;
                    case 81: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_TouchHold; break;
                    case 82: if (o.cls == 1) w.trigMut(o).touchToggleMode = parseIntFast(fv); break;
                    case 85: if (o.cls == 1) w.trigMut(o).easingRate = static_cast<float>(parseDoubleFast(fv, 2.0)); break;
                    case 87: o.multiTriggered = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 88: if (o.cls == 1) w.trigMut(o).compare = parseIntFast(fv); break;
                    case 90: if (o.cls == 1) w.trigMut(o).fySpeed = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 91: if (o.cls == 1) w.trigMut(o).fyDelay = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 92: if (o.cls == 1) w.trigMut(o).fyOffset = parseIntFast(fv); break;
                    case 93: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_TriggerOnExit; break;
                    case 94: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_DynamicBlock; break;
                    case 95: if (o.cls == 1) w.trigMut(o).itemID2 = parseIntFast(fv); break;
                    case 99: o.multiActivate = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 100: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_UseMoveTarget; break;
                    case 101: if (o.cls == 1) w.trigMut(o).moveTargetMode = parseIntFast(fv); break;
                    case 103: o.highDetail = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 104: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_CountMulti; break;
                    case 105: if (o.cls == 1) w.trigMut(o).fyMaxSpeed = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 108: w.trigMut(o).linkedGroup = parseIntFast(fv); break;
                    case 111:
                        if (parseIntFast(fv) != 0) {
                            if (o.trigger) o.tflags |= Obj::TF_DualMode;
                            if (o.cls == 1) w.trigMut(o).camFlags |= 1;
                        }
                        break;
                    case 115: o.ord = parseIntFast(fv); break;
                    case 116: o.hasNoEffects = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 123: o.animOnTrigger = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 117: o.reverse = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 120: if (o.cls == 1) w.trigMut(o).timeWarpMod = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 121: o.noTouch = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 128: o.scaleX = static_cast<float>(parseDoubleFast(fv, 1.0)); hasScaleX = true; break;
                    case 129: o.scaleY = static_cast<float>(parseDoubleFast(fv, 1.0)); hasScaleY = true; break;
                    case 131: o.rotX = static_cast<float>(parseDoubleFast(fv, 0.0)); hasRotX = true; break;
                    case 132: o.rotY = static_cast<float>(parseDoubleFast(fv, 0.0)); hasRotY = true; break;
                    case 134: o.passable = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 135: o.hide = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 136: o.nonStickX = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 137: o.iceBlock = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 138: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_TargetP1; break;
                    case 139: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_CountOverride; break;
                    case 141: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_LockCX; break;
                    case 142: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_LockCY; break;
                    case 143: if (o.cls == 1) w.trigMut(o).moveModX = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 144: if (o.cls == 1) w.trigMut(o).moveModY = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 148: if (o.cls == 1) w.trigMut(o).gravityValue = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 149: w.trigMut(o).force = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 160: if (oid == ObjId::OptionsTrigger) { int const m = parseIntFast(fv); if (m == 1 || m == -1 || m == 2) { w.trigMut(o).optFlags |= 1; if (m == 1) w.trigMut(o).optValues |= 1; } } break;
                    case 165: if (oid == ObjId::OptionsTrigger) { int const m = parseIntFast(fv); if (m == 1 || m == -1 || m == 2) { w.trigMut(o).optFlags |= 2; if (m == 1) w.trigMut(o).optValues |= 2; } } break;
                    case 170: o.channel = parseIntFast(fv); break;
                    case 593: if (oid == ObjId::OptionsTrigger) { int const m = parseIntFast(fv); if (m == 1 || m == -1 || m == 2) { w.trigMut(o).optFlags |= 8; if (m == 1) w.trigMut(o).optValues |= 8; } } break;
                    case 193: o.gripSlope = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 495: o.extraSticky = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 198: if (o.cls == 1) w.trigMut(o).touchPlayerMode = parseIntFast(fv); break;
                    case 199: if (oid == ObjId::OptionsTrigger) { int const m = parseIntFast(fv); if (m == 1 || m == -1 || m == 2) { w.trigMut(o).optFlags |= 4; if (m == 1) w.trigMut(o).optValues |= 4; } } break;
                    case 200: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_TargetP2; break;
                    case 201: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_FollowCPP; break;
                    case 274: {
                        size_t pg = 0;
                        while (pg < fv.size()) {
                            size_t dot = fv.find('.', pg);
                            if (dot == std::string_view::npos) dot = fv.size();
                            int const gid = parseIntFast(fv.substr(pg, dot - pg), 0);
                            if (gid > 0 && gid <= 9999) localParentGroups.push_back(gid);
                            pg = dot + 1;
                        }
                        break;
                    }
                    case 279: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_AreaParent; break;
                    case 284: o.singlePTouch = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 289: o.nonStickY = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 343: o.enterChannel = static_cast<short>(parseIntFast(fv)); break;
                    case 345: if (isTeleportObj) o.tpStaticForce = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 346: if (isTeleportObj) w.trigMut(o).tpStaticForceV = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 347: if (isTeleportObj) o.tpRedirectForce = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 348: if (isTeleportObj) w.trigMut(o).tpRedirectMin = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 349: if (isTeleportObj) w.trigMut(o).tpRedirectMax = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 350: if (isTeleportObj) w.trigMut(o).tpRedirectMod = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 351: if (isTeleportObj) o.tpSaveOffset = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 352: if (isTeleportObj) o.tpIgnoreX = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 353: if (isTeleportObj) o.tpIgnoreY = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 354: if (isTeleportObj) w.trigMut(o).tpGravity = parseIntFast(fv); break;
                    case 356: o.scaleStick = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 371: if (o.cls == 1) w.trigMut(o).zoom = static_cast<float>(parseDoubleFast(fv, 1.0)); break;
                    case 394: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_DirSnap; break;
                    case 395: if (o.cls == 1) w.trigMut(o).targetModCenter = parseIntFast(fv); break;
                    case 396: if (o.cls == 1) w.trigMut(o).dirDistance = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 397: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_Dynamic; break;
                    case 401: if (o.cls == 1) w.trigMut(o).rotTarget = parseIntFast(fv); break;
                    case 402: if (o.cls == 1) w.trigMut(o).rotOffset = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 441: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_SpawnOrdered; break;
                    case 442: {
                        size_t rp = 0;
                        while (rp < fv.size()) {
                            size_t dot = fv.find('.', rp);
                            if (dot == std::string_view::npos) dot = fv.size();
                            localRemap.push_back(parseIntFast(fv.substr(rp, dot - rp), 0));
                            rp = dot + 1;
                        }
                        break;
                    }
                    case 556: if (oid == 1268) w.trigMut(o).spawnDelayRange = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 443: if (isTeleportObj) o.tpStaticForceAdd = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 510: if (isTeleportObj) o.tpSnapGround = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 591: if (isTeleportObj) o.tpRedirectDash = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 78: if (o.cls == 1 && parseIntFast(fv) != 0) o.tflags |= Obj::TF_SubtractCount; break;
                    case 381: if (o.cls == 1 && parseIntFast(fv) != 0) o.tflags |= Obj::TF_PickupItem; break;
                    case 382: if (o.cls == 1 && parseIntFast(fv) != 0) o.tflags |= Obj::TF_CollectToggle; break;
                    case 383: if (o.cls == 1) w.trigMut(o).collectPoints = parseIntFast(fv); break;
                    // rotate gameplay trigger
                    case 166: if (isRotateGameplay) w.trigMut(o).rgMove = parseIntFast(fv); break;
                    case 167: if (isRotateGameplay) w.trigMut(o).rgGround = parseIntFast(fv); break;
                    case 168: if (isRotateGameplay && parseIntFast(fv) != 0) w.trigMut(o).rgFlags |= 1; break;
                    case 169: if (isRotateGameplay && parseIntFast(fv) != 0) w.trigMut(o).rgFlags |= 2; break;
                    case 171: if (isRotateGameplay && parseIntFast(fv) != 0) w.trigMut(o).rgFlags |= 4; break;
                    case 172: if (isRotateGameplay && parseIntFast(fv) != 0) w.trigMut(o).rgFlags |= 8; break;
                    case 173: if (isRotateGameplay) w.trigMut(o).rgChannel = parseIntFast(fv); break;
                    case 582: if (isRotateGameplay) w.trigMut(o).rgModX = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 583: if (isRotateGameplay) w.trigMut(o).rgModY = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 464: if (isTeleportObj) o.tpInstantCam = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 504: o.ringSpawnOnly = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 445: o.claimTouch = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 496: o.dontBoostY = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 511: o.extendedCollision = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 509: o.dontBoostX = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 446: o.material = static_cast<decltype(o.material)>(parseIntFast(fv)); break;
                    case 403: if (o.cls == 1) w.trigMut(o).dynEasing = parseIntFast(fv); break;
                    case 449: if (o.cls == 1) w.trigMut(o).countMult = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 516: if (o.cls == 1) w.trigMut(o).rotMinX = parseIntFast(fv); break;
                    case 517: if (o.cls == 1) w.trigMut(o).rotMinY = parseIntFast(fv); break;
                    case 518: if (o.cls == 1) w.trigMut(o).rotMaxX = parseIntFast(fv); break;
                    case 519: if (o.cls == 1) w.trigMut(o).rotMaxY = parseIntFast(fv); break;
                    case 526: if (isForceBlock) w.trigMut(o).forceMin = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 527: if (isForceBlock) w.trigMut(o).forceMax = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 528: if (isForceBlock) o.forceRelative = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 529: if (isForceBlock) o.forceRange = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 530: if (isForceBlock) w.trigMut(o).forceKey = parseIntFast(fv); break;
                    case 586: if (isDash) w.trigMut(o).dashSpeed = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 587: if (isDash) o.allowCollide = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 588: if (isDash) w.trigMut(o).endBoost = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 589: if (isDash) o.stopSlide = (parseIntFast(fv) != 0) ? 1 : 0; break;
                    case 590: if (isDash) w.trigMut(o).maxDuration = static_cast<float>(parseDoubleFast(fv, 0.0)); break;
                    case 534: if (o.cls == 1) w.trigMut(o).controlID = parseIntFast(fv); break;
                    case 535: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_TargetControlID; break;
                    case 540: if (oid == 1932) { w.trigMut(o).optFlags |= 16; if (parseIntFast(fv) != 0) w.trigMut(o).optFlags |= 1; } break;
                    case 541: if (oid == 1932) { w.trigMut(o).optFlags |= 16; if (parseIntFast(fv) != 0) w.trigMut(o).optFlags |= 2; } break;
                    case 542: if (oid == 1932) { w.trigMut(o).optFlags |= 16; if (parseIntFast(fv) != 0) w.trigMut(o).optFlags |= 4; } break;
                    case 543: if (oid == 1932) { w.trigMut(o).optFlags |= 16; if (parseIntFast(fv) != 0) w.trigMut(o).optFlags |= 8; } break;
                    case 544: if (parseIntFast(fv) != 0) o.tflags |= Obj::TF_Silent; break;
                    case 581: if (oid == 1268 && parseIntFast(fv) != 0) o.tflags |= Obj::TF_ResetRemap; break;
                    case 580: if (o.cls == 1) w.trigMut(o).stopCmd = parseIntFast(fv); break;
                    default: break;
                }
            }

            // key 121 (no touch) turns every object, triggers and speed portals included, into decoration
            if (o.noTouch) {
                o.type = Decoration;
                o.decoration = 1;
            }

            // Pure decoration without groups/parent roles can be skipped to keep WASM memory lean
            if (o.type == Decoration && o.cls != 1 && !hasGroups && localParentGroups.empty() &&
                !(o.tflags & (Obj::TF_GroupParent | Obj::TF_AreaParent))) {
                ++w.skippedDeco;
                continue;
            }

            if (!hasScaleX) o.scaleX = rawScale;
            if (!hasScaleY) o.scaleY = rawScale;
            if (!hasRot && hasRotX) o.rot = o.rotX;
            if (!hasRotX) o.rotX = o.rot;
            if (!hasRotY) o.rotY = o.rot;
            o.startX = o.x;
            o.startY = o.y;
            o.startRotX = o.rotX;
            o.startRotY = o.rotY;
            o.startScaleX = o.scaleX;
            o.startScaleY = o.scaleY;

            computeInitialGeom(o, spec->boxOffX, spec->boxOffY);

            // Attach 2.2 extended trigger properties whenever the simulator reads them via w.prop()
            if (wantsExtProps(oid)) {
                w.ext.push_back(parseExtProps(objStr));
                o.ext = static_cast<int>(w.ext.size()) - 1;
            }
            if (!localRemap.empty() && o.cls == 1) {
                if (w.spawnRemaps.empty()) w.spawnRemaps.emplace_back();
                std::vector<std::pair<int, int>> pairs;
                for (size_t k = 0; k + 1 < localRemap.size(); k += 2) pairs.emplace_back(localRemap[k], localRemap[k + 1]);
                w.spawnRemaps.push_back(std::move(pairs));
                w.trigMut(o).remapIdx = static_cast<int>(w.spawnRemaps.size()) - 1;
                o.tflags |= Obj::TF_HasRemap;
            }

            int const objIdx = static_cast<int>(w.objs.size());
            for (int pg : localParentGroups) groupParents.emplace_back(pg, objIdx);
            if (o.tf(Obj::TF_GroupParent) && hasGroups) {
                for (short g : w.groupsOf(o)) groupParents.emplace_back(static_cast<int>(g), objIdx);
            }
            if (oid == 747) blueTpIndices.push_back(objIdx);
            else if (oid == 749) {
                o.tpYellow = 1;
                orangeTpIndices.push_back(objIdx);
            }

            w.objs.push_back(std::move(o));
            ++res.gameplayObjects;
        }

        // Legacy blue teleport portals (id=747) in GD automatically spawn a paired orange exit portal (id=749)
        // at (blue.x, blue.y + tpYOffset) when not explicitly paired with a standalone 749.
        for (int bIdx : blueTpIndices) {
            Obj& blue = w.objs[static_cast<size_t>(bIdx)];
            float const dy = w.trigOf(blue).tpYOffset;
            Obj orange;
            orange.uid = nextUid++;
            orange.id = 749;
            orange.type = Decoration;
            orange.cls = 0;
            orange.tpYellow = 1;
            orange.x = blue.x;
            orange.y = blue.y + dy;
            orange.posX = blue.posX;
            orange.posY = blue.posY + static_cast<double>(dy);
            orange.startX = orange.x;
            orange.startY = orange.y;
            orange.rot = blue.rot;
            orange.rotX = blue.rotX;
            orange.rotY = blue.rotY;
            orange.scaleX = blue.scaleX;
            orange.scaleY = blue.scaleY;
            orange.width = 38.5f;
            orange.height = 90.f;
            orange.sws = 1.f;
            orange.shs = 1.f;
            orange.rect = Rect{orange.x - 19.25f, orange.y - 45.f, 38.5f, 90.f};
            // Orange portal shares groups with its blue portal so Move triggers move both together
            auto const bGrps = w.groupsOf(blue);
            std::vector<short> grpCopy(bGrps.begin(), bGrps.end());
            for (short g : grpCopy) w.addGroup(orange, g);
            w.trigMut(blue).tpOrange = orange.uid;
            w.objs.push_back(std::move(orange));
        }

        // Populate group parents table
        if (!groupParents.empty()) {
            int maxG = 0;
            for (auto const& [g, _] : groupParents) maxG = std::max(maxG, g);
            w.exportParents.assign(static_cast<size_t>(maxG) + 1, -1);
            for (auto const& [g, idx] : groupParents) {
                if (g >= 0 && g <= maxG && w.exportParents[static_cast<size_t>(g)] < 0)
                    w.exportParents[static_cast<size_t>(g)] = idx;
            }
        }

        // Level ceiling height: GD sets m_maxGameplayY = max(2790, maxObjY + 390) when dynamic level height (kA37) is enabled
        w.maxGameplayY = w.ySection ? std::max(2790.f, maxObjY + 390.f) : 2790.f;

        // Level length: GD places the end wall at max(lastObjectX + 340, 570)
        float const derivedLen = std::max(570.f, maxObjX + 340.f);
        w.length = (metaLength > 100.0) ? static_cast<float>(metaLength) : derivedLen;

        w.buildStatic();
        analyzeTriggers(w);
        w.buildPostAnalysis();

        if (res.unsupportedObjects > 0) {
            std::string msg = std::to_string(res.unsupportedObjects) + " unknown/unsupported object(s) skipped";
            if (!unknownSample.empty()) {
                msg += " (sample IDs: ";
                for (size_t k = 0; k < unknownSample.size(); ++k) {
                    if (k) msg += ", ";
                    msg += std::to_string(unknownSample[k]);
                }
                msg += ")";
            }
            res.warning = std::move(msg);
        }

        if (w.platformer) {
            if (!res.warning.empty()) res.warning += "; ";
            res.warning += "platformer physics are not supported in classic simulator preview";
        }
        res.ok = true;
        return res;
    }

}  // namespace ap::sim
