// Windows x64, Geometry Dash 2.2091.

#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_WINDOWS

#include "platform.hpp"

#include <Windows.h>

#include <array>
#include <cstddef>
#include <cstring>

using namespace geode::prelude;

namespace ap::platform {

    namespace {
        // GameToolbox::fast_rand state, the rng of random triggers
        constexpr uintptr_t kFastRandState = 0x90bf68;
        // second rng, used by teleport portals and the area trigger variance values
        constexpr uintptr_t kTeleportRandState = 0x90bff0;

        // Verified against GeometryDash.exe 2.2091 (ImageBase 0x140000000).
        // 0x1403408df..0x140340921 (66 bytes) computes edi = max(1, roundf(dt*240/min(tw,1))).
        // Instruction at 0x140340921 is `mov [rsp+0x24], edi`, so writing edi and jumping there
        // sets both edi and [rsp+0x24]. xmm10 is overwritten at 0x140340a30 before any read,
        // and rax is volatile across the roundf call at 0x14034090f.
        constexpr uintptr_t kStepCountPatchRva = 0x3408df;
        constexpr size_t kStepCountPatchLen = 0x42;
        constexpr std::array<uint8_t, kStepCountPatchLen> kVanillaStepBytes = {
            0xf3, 0x0f, 0x10, 0x86, 0x30, 0x03, 0x00, 0x00,
            0xf3, 0x44, 0x0f, 0x10, 0x15, 0x90, 0x47, 0x4f,
            0x00, 0xf3, 0x41, 0x0f, 0x5d, 0xc2, 0x0f, 0x5a,
            0xc0, 0x41, 0x0f, 0x28, 0xcf, 0xf2, 0x0f, 0x5e,
            0xc8, 0xf2, 0x0f, 0x59, 0x0d, 0xe8, 0x49, 0x4f,
            0x00, 0x0f, 0x57, 0xc0, 0xf2, 0x0f, 0x5a, 0xc1,
            0xff, 0x15, 0x73, 0xdb, 0x38, 0x00, 0x41, 0x0f,
            0x28, 0xca, 0xf3, 0x0f, 0x5f, 0xc8, 0xf3, 0x0f,
            0x2c, 0xf9,
        };

        uint64_t& stateAt(uintptr_t rva) { return *reinterpret_cast<uint64_t*>(geode::base::get() + rva); }

        // the bindings name these members; this keeps their places checked against what was found in the game's code
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
        static_assert(offsetof(PlayLayer, m_randomSeed) == 0x33e0);
        static_assert(offsetof(GJBaseGameLayer, m_gameState) + offsetof(GJGameState, m_commandIndex) == 0x3e0);
        static_assert(offsetof(GJBaseGameLayer, m_processedAreaObjects) == 0xe60);
        static_assert(offsetof(GJBaseGameLayer, m_processedAreaObjectsCount) == 0xf08);
        static_assert(offsetof(GJBaseGameLayer, m_varianceValues) == 0x11ac);
        static_assert(offsetof(GameObject, m_varianceIndex) == 0x3f4);
        static_assert(offsetof(GameObject, m_unk4CC) == 0x4e4);
        static_assert(offsetof(GameObject, m_isDecoration2) == 0x512);
        static_assert(offsetof(EnhancedGameObject, m_animationRandomizedStartValue) == 0x558);
        static_assert(offsetof(EnhancedGameObject, m_animationStart) == 0x55c);
        static_assert(offsetof(EnhancedGameObject, m_unk540) == 0x560);
        static_assert(offsetof(EnhancedGameObject, m_unk544) == 0x564);
        static_assert(offsetof(EnhancedGameObject, m_visible) == 0x570);
#pragma clang diagnostic pop
    }

    uint64_t rngState() { return stateAt(kFastRandState); }
    void setRngState(uint64_t state) { stateAt(kFastRandState) = state; }

    TeleportRng teleportRng() { return TeleportRng::Separate; }
    uint64_t teleportRngState() { return stateAt(kTeleportRandState); }
    void setTeleportRngState(uint64_t state) { stateAt(kTeleportRandState) = state; }
    void observeLevelInit(GJBaseGameLayer*) {}

    int physicalCores() {
        DWORD length = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
        if (length == 0) return 0;
        std::vector<uint8_t> buffer(length);
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data());
        if (!GetLogicalProcessorInformationEx(RelationProcessorCore, info, &length)) return 0;
        int cores = 0;
        for (DWORD offset = 0; offset + sizeof(DWORD) * 2 <= length;) {
            auto* entry = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data() + offset);
            if (entry->Size == 0) break;
            if (entry->Relationship == RelationProcessorCore) ++cores;
            offset += entry->Size;
        }
        return cores;
    }

    int reservedCores() { return 1; }
    int fastCores() { return 0; }

    void lowerThreadPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }

    size_t totalMemoryMb() {
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof memory;
        return GlobalMemoryStatusEx(&memory) ? static_cast<size_t>(memory.ullTotalPhys >> 20) : 0;
    }

    size_t freeMemoryMb() {
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof memory;
        return GlobalMemoryStatusEx(&memory) ? static_cast<size_t>(memory.ullAvailPhys >> 20) : 0;
    }

    std::string const& stepCountProblem() {
        static std::string const none;
        return none;
    }

    uint8_t* stepCountAddress() { return reinterpret_cast<uint8_t*>(geode::base::get() + kStepCountPatchRva); }

    bool stepCountIntact(size_t* firstDiff) {
        uint8_t const* const code = stepCountAddress();
        for (size_t i = 0; i < kStepCountPatchLen; ++i) {
            if (code[i] == kVanillaStepBytes[i]) continue;
            if (firstDiff) *firstDiff = i;
            return false;
        }
        return true;
    }

    ByteVector stepCountPatch(void const* counter) {
        ByteVector bytes(kStepCountPatchLen, 0x90);
        // movabs rax, counter
        bytes[0] = 0x48;
        bytes[1] = 0xB8;
        uint64_t const address = reinterpret_cast<uint64_t>(counter);
        std::memcpy(&bytes[2], &address, sizeof address);
        // mov edi, dword ptr [rax]
        bytes[10] = 0x8B;
        bytes[11] = 0x38;
        // jmp rel32 to the end of the patch (0x340921)
        bytes[12] = 0xE9;
        int32_t const rel = static_cast<int32_t>(kStepCountPatchLen - 17);
        std::memcpy(&bytes[13], &rel, sizeof rel);
        return bytes;
    }

    uint32_t stepCountBits(uint32_t steps) { return steps; }

}

#endif
