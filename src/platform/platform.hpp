// Everything that depends on the operating system or on the game's binary: addresses, code patches, threads, memory.
// One file per system implements it (windows.cpp, android.cpp, apple.cpp); the rest of the mod only uses these functions.
// A feature that could not be confirmed on a system is reported as missing here, never guessed.

#pragma once

#include <Geode/Geode.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace ap::platform {

    // phones and tablets: no keys, touch buttons and larger windows
#if defined(GEODE_IS_ANDROID) || defined(GEODE_IS_IOS)
    inline constexpr bool kTouch = true;
#else
    inline constexpr bool kTouch = false;
#endif

    // the simulator was checked against the real game on Windows only; elsewhere the mod checks itself (path_check.hpp)
#if defined(GEODE_IS_WINDOWS)
    inline constexpr bool kPathCheck = false;
#else
    inline constexpr bool kPathCheck = true;
#endif

    // state of the game's main rng (random triggers)
    uint64_t rngState();
    void setRngState(uint64_t state);

    // the rng of teleports with several targets and of the area triggers' random values
    enum class TeleportRng {
        Unknown,   // not found: those teleports can't be predicted
        Separate,  // a state of its own, readable with teleportRngState
        Shared,    // the same state as the main rng
    };
    TeleportRng teleportRng();
    uint64_t teleportRngState();
    void setTeleportRngState(uint64_t state);
    // looks for it in the random values the game just drew for a new level (nothing to do where the address is known)
    void observeLevelInit(GJBaseGameLayer* layer);

    // search threads
    int physicalCores();       // 0 if unknown
    int reservedCores();       // cores a live search leaves to the game
    int fastCores();           // cores worth a search thread, 0 to use the physical cores
    void lowerThreadPriority();

    // memory in MB, 0 if unknown
    size_t totalMemoryMb();
    size_t freeMemoryMb();

    // The place in GJBaseGameLayer::update that computes how many steps a frame plays.
    // Empty text if TPS Bypass can work here, otherwise the reason it can't.
    std::string const& stepCountProblem();
    uint8_t* stepCountAddress();
    // true if the code there is still the game's own; otherwise the offset of the first changed byte
    bool stepCountIntact(size_t* firstDiff = nullptr);
    // code that loads the step count from counter instead
    geode::ByteVector stepCountPatch(void const* counter);
    // how the patched code wants the number (an int on most systems, a float on some)
    uint32_t stepCountBits(uint32_t steps);

}
