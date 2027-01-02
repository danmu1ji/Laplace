// Finds out whether the game draws the area triggers' random values (and random teleport targets, same file of the
// game) from the main rng. Needs no address: the values of a new level are the last outputs of the generator, so
// walking the main state back must give them again.

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ap::platform {

    // values: what the game drew with (output / 32767) * 2 - 1, in order; state: the main rng right after
    inline bool drewFromMainRng(float const* values, size_t count, uint64_t state) {
        constexpr uint32_t kMul = 214013u;
        constexpr uint32_t kInc = 2531011u;
        constexpr uint32_t kMulInverse = [] {
            uint32_t inverse = kMul;
            for (int i = 0; i < 5; ++i) inverse *= 2u - kMul * inverse;
            return inverse;
        }();
        constexpr size_t kChecked = 8;
        constexpr int kMaxLaterDraws = 20000;
        if (count < kChecked) return false;
        uint32_t last = static_cast<uint32_t>(state);
        for (int later = 0; later < kMaxLaterDraws; ++later) {
            uint32_t s = last;
            size_t same = 0;
            for (; same < kChecked; ++same) {
                float const drawn = static_cast<float>((s >> 16) & 0x7fffu) / 32767.f * 2.f - 1.f;
                if (std::fabs(drawn - values[count - 1 - same]) > 1e-5f) break;
                s = (s - kInc) * kMulInverse;
            }
            if (same == kChecked) return true;
            last = (last - kInc) * kMulInverse;
        }
        return false;
    }

}
