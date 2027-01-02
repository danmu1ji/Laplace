cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

project(Laplace VERSION 1.1.0)

add_library(${PROJECT_NAME} SHARED
    src/main.cpp
    src/ghosts.cpp
    src/secret_report.cpp
    src/settings.cpp
    src/tps_bypass.cpp
    src/log.cpp
    src/long_search.cpp
    src/path_check.cpp
    src/platform/android.cpp
    src/platform/apple.cpp
    src/platform/windows.cpp
    src/player_state.cpp
    src/macro.cpp
    src/engine.cpp
    src/editor.cpp
    src/input_recorder.cpp
    src/simplanner.cpp
    src/world_export.cpp
    sim/archive.cpp
    sim/campaign.cpp
    sim/collision.cpp
    sim/collision2.cpp
    sim/physics.cpp
    sim/step.cpp
    sim/swift.cpp
    sim/enter_effects.cpp
    sim/rotation.cpp
    sim/route_path.cpp
    sim/slopes.cpp
    sim/world.cpp
    sim/recording.cpp
    sim/live_polish.cpp
    sim/robust.cpp
    sim/search.cpp
    sim/search_archive.cpp
    sim/search_backoff.cpp
    sim/search_causes.cpp
    sim/search_costs.cpp
    sim/search_debt.cpp
    sim/search_expand.cpp
    sim/search_intent.cpp
    sim/search_layer.cpp
    sim/search_maps.cpp
    sim/search_portals.cpp
    sim/search_restart.cpp
    sim/secret_ways.cpp
    sim/timeline.cpp
    sim/triggers.cpp
    sim/triggers_analyze.cpp
    sim/triggers_area.cpp
    sim/triggers_blocks.cpp
    sim/triggers_commands.cpp
    sim/triggers_fire.cpp
    sim/triggers_follow.cpp
    sim/triggers_groups.cpp
    sim/triggers_items.cpp
    sim/triggers_move.cpp
    sim/triggers_positions.cpp
    sim/triggers_state.cpp
    sim/camera.cpp
    src/objwatch.cpp
    src/overlay.cpp
    src/recorder.cpp
    src/ui/common.cpp
    src/ui/menu.cpp
    src/ui/touch.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE src)

# RelWithDebInfo passes /Ob1, which inlines only functions marked inline; the last /Ob wins
if (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE $<$<CONFIG:RelWithDebInfo>:/Ob2>)
endif()

if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if (CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        target_compile_options(${PROJECT_NAME} PRIVATE /clang:-ffp-contract=off /clang:-fno-fast-math)
    else()
        target_compile_options(${PROJECT_NAME} PRIVATE -ffp-contract=off -fno-fast-math)
    endif()
elseif (MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /fp:precise)
endif()

# On 64 bit ARM the game is compiled with fused multiply-add (one rounding for a * b + c), so its physics differ from
# the Windows game in the last digit. This makes the simulator's code do the same: GCC, which builds the Android game,
# also fuses across statements (fast), Apple's Clang only inside an expression (on). No effect on x86.
set(_lap_fused_default OFF)
if (APPLE OR (ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a"))
    set(_lap_fused_default ON)
endif()
option(LAPLACE_FUSED "Simulate a game that was compiled with fused multiply-add" ${_lap_fused_default})
if (LAPLACE_FUSED)
    file(GLOB _lap_sim_sources ${CMAKE_CURRENT_SOURCE_DIR}/sim/*.cpp)
    target_compile_definitions(${PROJECT_NAME} PRIVATE AP_SIM_FUSED)
    set_source_files_properties(${_lap_sim_sources} PROPERTIES COMPILE_OPTIONS "-ffp-contract=$<IF:$<BOOL:${APPLE}>,on,fast>")
endif()
if (NOT WIN32)
    target_compile_definitions(${PROJECT_NAME} PRIVATE AP_SIM_LIBCXX)
endif()

# The profile holds MSVC-ABI names, so it only applies to Windows builds with Clang (which is what
# CI uses). LTO needs no option here: build-geode-mod already turns it on.
option(LAPLACE_PGO "Use the bundled Clang PGO profile" ON)
if (LAPLACE_PGO AND WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(LAPLACE_PGO_PROFILE "${CMAKE_CURRENT_SOURCE_DIR}/tools/pgo/laplace.profdata" CACHE FILEPATH "PGO profile for -fprofile-instr-use")
    if (EXISTS "${LAPLACE_PGO_PROFILE}")
        # Stale functions are built without profile data; Clang's out-of-date warning stays on so it shows.
        set(_lap_pgo_flags "-fprofile-instr-use=${LAPLACE_PGO_PROFILE}" -Wno-profile-instr-unprofiled)
        if (CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            list(TRANSFORM _lap_pgo_flags PREPEND "/clang:")
        endif()
        # A profile written in a different LLVM format version makes Clang
        # error out; probe first so a compiler update only drops PGO.
        include(CheckCXXSourceCompiles)
        unset(LAPLACE_PGO_PROFILE_READABLE CACHE)
        string(JOIN " " CMAKE_REQUIRED_FLAGS ${_lap_pgo_flags})
        check_cxx_source_compiles("int main(){return 0;}" LAPLACE_PGO_PROFILE_READABLE)
        unset(CMAKE_REQUIRED_FLAGS)
        if (LAPLACE_PGO_PROFILE_READABLE)
            target_compile_options(${PROJECT_NAME} PRIVATE ${_lap_pgo_flags})
            message(STATUS "Laplace: PGO enabled with ${LAPLACE_PGO_PROFILE}")
        else()
            message(WARNING "Laplace: bundled PGO profile is not readable by this Clang; building without PGO")
        endif()
    else()
        message(WARNING "Laplace: PGO profile not found at ${LAPLACE_PGO_PROFILE}; building without PGO")
    endif()
endif()

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "Unable to find Geode SDK! Please define GEODE_SDK environment variable to point to Geode")
else()
    message(STATUS "Found Geode: $ENV{GEODE_SDK}")
endif()

if (NOT DEFINED ENV{GEODE_BINDINGS_REPO_PATH} AND NOT GEODE_BINDINGS_REPO_PATH)
    include(FetchContent)
    FetchContent_Declare(ap_bindings
        GIT_REPOSITORY https://github.com/geode-sdk/bindings.git
        GIT_TAG 0458ad657dd4ff7ba5c9da85dee38c6fc82dc1ed
        SOURCE_SUBDIR no-cmake-here
    )
    FetchContent_MakeAvailable(ap_bindings)
    set(GEODE_BINDINGS_REPO_PATH ${ap_bindings_SOURCE_DIR})
endif()
set(SKIP_BUILDING_CODEGEN OFF)

add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

setup_geode_mod(${PROJECT_NAME})
