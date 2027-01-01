// Android, Geometry Dash 2.2091. The game's functions are exported symbols, so addresses come from the linker.

#include <Geode/platform/cplatform.h>
#ifdef GEODE_IS_ANDROID

#include "platform.hpp"
#include "shared_rng.hpp"
#include "step_count_arm64.hpp"

#include "../log.hpp"

#include <dlfcn.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <fstream>

using namespace geode::prelude;

namespace ap::platform {

    namespace {
        TeleportRng s_teleportRng = TeleportRng::Unknown;

        // one number of /sys/devices/system/cpu/cpu<core>/, 0 if it can't be read
        long cpuValue(int core, char const* name) {
            std::ifstream file(fmt::format("/sys/devices/system/cpu/cpu{}/{}", core, name));
            long value = 0;
            return file >> value ? value : 0;
        }

        // Phones mix fast and slow cores. A slow one holds the whole search back, since every tick waits for all
        // threads, so only cores with at least 60 % of the best one's power (or 70 % of its clock) count.
        int countFastCores() {
            int const cores = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
            auto count = [cores](char const* name, double part) {
                std::vector<long> values;
                for (int core = 0; core < cores; ++core)
                    if (long const value = cpuValue(core, name); value > 0) values.push_back(value);
                if (static_cast<int>(values.size()) != cores || values.empty()) return 0;
                double const least = part * static_cast<double>(*std::max_element(values.begin(), values.end()));
                return static_cast<int>(std::count_if(values.begin(), values.end(), [least](long value) { return static_cast<double>(value) >= least; }));
            };
            int const byClock = count("cpufreq/cpuinfo_max_freq", 0.7);
            int const byPower = count("cpu_capacity", 0.6);
            if (byClock > 0 && byPower > 0) return std::min(byClock, byPower);
            if (byClock + byPower > 0) return byClock + byPower;
            return std::max(1, cores / 2);
        }

        size_t memInfoMb(std::string_view name) {
            std::ifstream file("/proc/meminfo");
            std::string key;
            size_t kilobytes = 0;
            std::string unit;
            while (file >> key >> kilobytes) {
                std::getline(file, unit);
                if (key == name) return kilobytes / 1024;
            }
            return 0;
        }

#ifdef GEODE_IS_ANDROID64
        // GJBaseGameLayer::update + 0x1f4: steps = max(1, round(time * 240 / min(speed, 1)))
        constexpr size_t kStepOffset = 0x1f4;
        constexpr size_t kStepBytes = 40;
        constexpr uint64_t kStepHash = 0x237b62a4490862a5ull;

        struct StepPlace {
            uint8_t* code = nullptr;
            std::array<uint8_t, kStepBytes> original{};
            std::string problem;
        };

        StepPlace const& stepPlace() {
            static StepPlace const place = [] {
                StepPlace result;
                auto* update = static_cast<uint8_t*>(dlsym(RTLD_DEFAULT, "_ZN15GJBaseGameLayer6updateEf"));
                if (!update) {
                    result.problem = "the game's update function was not found";
                    return result;
                }
                std::memcpy(result.original.data(), update + kStepOffset, kStepBytes);
                if (uint64_t const hash = arm64::fnv1a(result.original.data(), kStepBytes); hash != kStepHash) {
                    result.problem = "this build of the game is not the one it was made for, or another mod changed it";
                    Log::printf("tps bypass: unknown code at update + 0x{:x} (hash {:016x})", kStepOffset, hash);
                    return result;
                }
                result.code = update + kStepOffset;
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

    int physicalCores() { return static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)); }
    int reservedCores() { return 2; }

    int fastCores() {
        static int const cores = countFastCores();
        return cores;
    }

    // a little below the game's threads; 10 and more would move the thread to the slow cores
    void lowerThreadPriority() { setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 4); }

    size_t totalMemoryMb() { return memInfoMb("MemTotal:"); }
    size_t freeMemoryMb() { return memInfoMb("MemAvailable:"); }

#ifdef GEODE_IS_ANDROID64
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
        auto const code = arm64::androidStepCode(reinterpret_cast<uint64_t>(counter));
        ByteVector bytes(code.size() * sizeof(uint32_t));
        std::memcpy(bytes.data(), code.data(), bytes.size());
        return bytes;
    }
#else
    std::string const& stepCountProblem() {
        static std::string const problem = "it only works in the 64 bit version of the game";
        return problem;
    }
    uint8_t* stepCountAddress() { return nullptr; }
    bool stepCountIntact(size_t*) { return false; }
    ByteVector stepCountPatch(void const*) { return {}; }
#endif

    uint32_t stepCountBits(uint32_t steps) { return steps; }

}

#endif
