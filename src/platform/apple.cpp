// Mac (Intel and Apple chips) and iOS, Geometry Dash 2.2091. Addresses of functions come from the Geode bindings.

#include <Geode/platform/cplatform.h>
#if defined(GEODE_IS_MACOS) || defined(GEODE_IS_IOS)

#include "platform.hpp"
#include "shared_rng.hpp"
#include "step_count_arm64.hpp"

#include "../log.hpp"

#include <mach/mach.h>
#include <pthread.h>
#include <sys/sysctl.h>
#ifdef GEODE_IS_IOS
#include <os/proc.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>

using namespace geode::prelude;

namespace ap::platform {

    namespace {
        TeleportRng s_teleportRng = TeleportRng::Unknown;

        template <class T>
        T systemValue(char const* name) {
            T value{};
            size_t size = sizeof value;
            return sysctlbyname(name, &value, &size, nullptr, 0) == 0 && size == sizeof value ? value : T{};
        }

#ifdef GEODE_IS_IOS
        // in GJBaseGameLayer::update: steps = max(1, round(time * 240 / min(speed, 1))). The hash covers the 32 bytes
        // from here on; the last instruction of them belongs to the code after the computation and stays.
        constexpr uintptr_t kStepCode = 0x29a860;
        constexpr size_t kHashedBytes = 32;
        constexpr size_t kStepBytes = 28;
        constexpr uint64_t kStepHash = 0xd553efbcf73084aaull;

        struct StepPlace {
            uint8_t* code = nullptr;
            std::array<uint8_t, kStepBytes> original{};
            std::string problem;
        };

        StepPlace const& stepPlace() {
            static StepPlace const place = [] {
                StepPlace result;
                if (Loader::get()->isPatchless()) {
                    result.problem = "this installation of Geode can't change the game's code while it runs (no JIT)";
                    return result;
                }
                auto* code = reinterpret_cast<uint8_t*>(geode::base::get() + kStepCode);
                if (uint64_t const hash = arm64::fnv1a(code, kHashedBytes); hash != kStepHash) {
                    result.problem = "this build of the game is not the one it was made for, or another mod changed it";
                    Log::printf("tps bypass: unknown code at 0x{:x} (hash {:016x})", kStepCode, hash);
                    return result;
                }
                std::memcpy(result.original.data(), code, kStepBytes);
                result.code = code;
                return result;
            }();
            return place;
        }
#endif
    }

    uint64_t rngState() { return GameToolbox::getfast_srand(); }
    void setRngState(uint64_t state) { GameToolbox::fast_srand(state); }

    TeleportRng teleportRng() { return s_teleportRng; }
    uint64_t teleportRngState() { return s_teleportRng == TeleportRng::Shared ? rngState() : 0; }
    void setTeleportRngState(uint64_t) {}

    void observeLevelInit(GJBaseGameLayer* layer) {
        auto const& values = layer->m_varianceValues;
        bool const shared = drewFromMainRng(values.data(), values.size(), rngState());
        s_teleportRng = shared ? TeleportRng::Shared : TeleportRng::Unknown;
        Log::printf("random values of the level: {}", shared ? "drawn from the main rng" : "not from the main rng");
    }

    int physicalCores() { return systemValue<int>("hw.physicalcpu"); }

#ifdef GEODE_IS_IOS
    int reservedCores() { return 2; }
#else
    int reservedCores() { return 1; }
#endif

    // the performance cores of Apple chips; Intel Macs have one kind of core
    int fastCores() { return systemValue<int>("hw.nperflevels") > 1 ? systemValue<int>("hw.perflevel0.physicalcpu") : 0; }

    // below the game's threads, but not so low that the system moves it to the efficiency cores
    void lowerThreadPriority() { pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, -10); }

    size_t totalMemoryMb() { return static_cast<size_t>(systemValue<uint64_t>("hw.memsize") >> 20); }

    size_t freeMemoryMb() {
#ifdef GEODE_IS_IOS
        return os_proc_available_memory() >> 20;
#else
        vm_statistics64_data_t memory{};
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&memory), &count) != KERN_SUCCESS) return 0;
        return static_cast<size_t>((static_cast<uint64_t>(memory.free_count) + memory.inactive_count) * vm_kernel_page_size >> 20);
#endif
    }

#ifdef GEODE_IS_IOS
    std::string const& stepCountProblem() { return stepPlace().problem; }
    uint8_t* stepCountAddress() { return stepPlace().code; }

    bool stepCountIntact(size_t* firstDiff) {
        auto const& place = stepPlace();
        if (!place.code) return false;
        for (size_t i = 0; i < kStepBytes; ++i) {
            if (place.code[i] == place.original[i]) continue;
            if (firstDiff) *firstDiff = i;
            return false;
        }
        return true;
    }

    ByteVector stepCountPatch(void const* counter) {
        auto const code = arm64::appleStepCode(reinterpret_cast<uint64_t>(counter), kStepBytes / sizeof(uint32_t));
        ByteVector bytes(code.size() * sizeof(uint32_t));
        std::memcpy(bytes.data(), code.data(), bytes.size());
        return bytes;
    }

    // the count is a float there
    uint32_t stepCountBits(uint32_t steps) { return std::bit_cast<uint32_t>(static_cast<float>(steps)); }
#else
    // On the Mac the game computes the time of a frame inside update itself, so the hook that gives it the exact time
    // is never called there.
    std::string const& stepCountProblem() {
        static std::string const problem = "it is not available on the Mac yet";
        return problem;
    }
    uint8_t* stepCountAddress() { return nullptr; }
    bool stepCountIntact(size_t*) { return false; }
    ByteVector stepCountPatch(void const*) { return {}; }
    uint32_t stepCountBits(uint32_t steps) { return steps; }
#endif

}

#endif
