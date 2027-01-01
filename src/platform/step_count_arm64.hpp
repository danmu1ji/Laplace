// Finds the step count computation inside GJBaseGameLayer::update on 64 bit ARM, by what the code does instead of by a
// fixed address, and builds the code that replaces its result. No dependency on Geode: tools/stepcount_test.cpp runs it.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace ap::platform::arm64 {

    struct StepSite {
        size_t word = 0;     // first instruction to replace, counted from the start of the searched code
        size_t words = 0;    // how many
        int result = 0;      // register that holds the step count afterwards (w or s)
        bool isFloat = false;
    };

    namespace detail {
        constexpr uint32_t rd(uint32_t i) { return i & 31; }
        constexpr uint32_t rn(uint32_t i) { return (i >> 5) & 31; }
        constexpr uint32_t rm(uint32_t i) { return (i >> 16) & 31; }

        constexpr bool isFdivD(uint32_t i) { return (i & 0xFFE0FC00) == 0x1E601800; }
        constexpr bool isFmulD(uint32_t i) { return (i & 0xFFE0FC00) == 0x1E600800; }
        constexpr bool isFmovDFour(uint32_t i) { return (i & 0xFFFFFFE0) == 0x1E621000; }
        constexpr bool isFmovSOne(uint32_t i) { return (i & 0xFFFFFFE0) == 0x1E2E1000; }
        constexpr bool isFcvtDtoS(uint32_t i) { return (i & 0xFFFFFC00) == 0x1E624000; }
        constexpr bool isFcvtStoD(uint32_t i) { return (i & 0xFFFFFC00) == 0x1E22C000; }
        constexpr bool isFrintaS(uint32_t i) { return (i & 0xFFFFFC00) == 0x1E264000; }
        constexpr bool isFcmpS(uint32_t i) { return (i & 0xFFE0FC0F) == 0x1E202000; }  // fcmp and fcmpe, also with 0.0
        constexpr bool isFcselS(uint32_t i) { return (i & 0xFFE00C00) == 0x1E200C00; }
        constexpr bool isFmaxS(uint32_t i) { return (i & 0xFFE0FC00) == 0x1E204800 || (i & 0xFFE0FC00) == 0x1E206800; }
        constexpr bool isFcvtzsWS(uint32_t i) { return (i & 0xFFFFFC00) == 0x1E380000; }

        // the operations the rounding and the "at least 1" may be made of; none touches memory or jumps
        constexpr bool isRounding(uint32_t i) {
            return isFcvtDtoS(i) || isFrintaS(i) || isFmovSOne(i) || isFcmpS(i) || isFcselS(i) || isFmaxS(i);
        }
    }

    // Android (GCC): time / min(warp, 1), times 4, rounded, at least 1, as an int. Only the part after the product is
    // replaced, so the two doubles stay as the game computed them.
    inline std::optional<StepSite> findAndroidStepSite(uint32_t const* code, size_t count) {
        using namespace detail;
        std::optional<StepSite> found;
        for (size_t i = 0; i + 9 <= count; ++i) {
            if (!isFdivD(code[i]) || !isFmovDFour(code[i + 1]) || !isFmulD(code[i + 2])) continue;
            uint32_t const quotient = rd(code[i]);
            uint32_t const four = rd(code[i + 1]);
            uint32_t const product = code[i + 2];
            if (!((rn(product) == quotient && rm(product) == four) || (rn(product) == four && rm(product) == quotient))) continue;
            bool rounds = false;
            bool clamps = false;
            bool narrows = false;
            bool clean = true;
            for (size_t k = i + 3; k < i + 8 && clean; ++k) {
                clean = isRounding(code[k]);
                rounds = rounds || isFrintaS(code[k]);
                clamps = clamps || isFcselS(code[k]) || isFmaxS(code[k]);
                narrows = narrows || (isFcvtDtoS(code[k]) && rn(code[k]) == rd(product));
            }
            if (!clean || !rounds || !clamps || !narrows || !isFcvtzsWS(code[i + 8])) continue;
            if (found) return std::nullopt;  // two places look right: not safe
            found = StepSite{i + 3, 6, static_cast<int>(rd(code[i + 8])), false};
        }
        return found;
    }

    // loads the 32 bits at counter into the result register, padded with nops to the replaced length
    inline std::vector<uint32_t> stepPatch(StepSite const& site, uint64_t counter) {
        constexpr uint32_t kScratch = 9;  // x9 is never kept across a call
        std::vector<uint32_t> words;
        for (uint32_t part = 0; part < 4; ++part) {
            uint32_t const bits = static_cast<uint32_t>(counter >> (16 * part)) & 0xFFFF;
            words.push_back((part == 0 ? 0xD2800000u : 0xF2800000u) | (part << 21) | (bits << 5) | kScratch);
        }
        words.push_back((site.isFloat ? 0xBD400000u : 0xB9400000u) | (kScratch << 5) | static_cast<uint32_t>(site.result));
        while (words.size() < site.words) words.push_back(0xD503201Fu);
        return words;
    }

}
