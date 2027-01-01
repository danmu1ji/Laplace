// The place in GJBaseGameLayer::update that computes the step count, on 64 bit ARM: checked by a hash of the game's
// own bytes, then replaced with code that loads the number from a variable of the mod.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ap::platform::arm64 {

    constexpr uint64_t fnv1a(uint8_t const* bytes, size_t size) {
        uint64_t hash = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < size; ++i) hash = (hash ^ bytes[i]) * 0x100000001b3ull;
        return hash;
    }

    constexpr uint32_t kNop = 0xD503201F;
    constexpr uint32_t kScratch = 9;  // x9 never survives a call, so the game keeps nothing in it here

    // x9 = value
    inline void loadAddress(std::vector<uint32_t>& code, uint64_t value) {
        for (uint32_t part = 0; part < 4; ++part) {
            uint32_t const bits = static_cast<uint32_t>(value >> (16 * part)) & 0xFFFF;
            code.push_back((part == 0 ? 0xD2800000u : 0xF2800000u) | (part << 21) | (bits << 5) | kScratch);
        }
    }

    // Android: the replaced code leaves the count in w0, as a double in d0, and in the frame at x29 + 0xd0
    inline std::vector<uint32_t> androidStepCode(uint64_t counter) {
        std::vector<uint32_t> code;
        loadAddress(code, counter);
        code.push_back(0xB9400000u | (kScratch << 5));  // ldr w0, [x9]
        code.push_back(0x1E620000u);                    // scvtf d0, w0
        code.push_back(0xB900D3A0u);                    // str w0, [x29, #0xd0]
        while (code.size() < 10) code.push_back(kNop);
        return code;
    }

    // iOS: the replaced code leaves the count in s0
    inline std::vector<uint32_t> appleStepCode(uint64_t counter, size_t words) {
        std::vector<uint32_t> code;
        loadAddress(code, counter);
        code.push_back(0xBD400000u | (kScratch << 5));  // ldr s0, [x9]
        while (code.size() < words) code.push_back(kNop);
        return code;
    }

}
