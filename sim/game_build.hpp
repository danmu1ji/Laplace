// Which build of the game the simulator imitates. The same source gives slightly different results on each platform:
// the compiler may fuse a * b + c into one rounding, and the order of equal elements depends on the standard library.

#pragma once

namespace ap::sim {

    // set by the build together with the compiler's contraction option (LAPLACE_FUSED in CMakeLists.txt)
#if defined(AP_SIM_FUSED) && (defined(__aarch64__) || defined(_M_ARM64))
    inline constexpr bool kGameFuses = true;
#else
    inline constexpr bool kGameFuses = false;
#endif

    // Android, Mac and iOS: libc++ and the system's qsort. Otherwise the Microsoft library, which the simulator copies.
#if defined(AP_SIM_LIBCXX)
    inline constexpr bool kGameLibcxx = true;
#else
    inline constexpr bool kGameLibcxx = false;
#endif

    inline constexpr char const* kGameBuildName = kGameLibcxx ? (kGameFuses ? "libc++, fused multiply-add" : "libc++, separate multiply and add")
                                                              : (kGameFuses ? "Microsoft library, fused multiply-add" : "Microsoft library, separate multiply and add");

}
