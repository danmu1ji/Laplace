cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

project(Laplace VERSION 1.1.0)

add_library(${PROJECT_NAME} SHARED
    src/main.cpp
    src/settings.cpp
    src/tps_bypass.cpp
    src/log.cpp
    src/player_state.cpp
    src/macro.cpp
    src/engine.cpp
    src/editor.cpp
    src/input_recorder.cpp
    src/simplanner.cpp
    src/world_export.cpp
    sim/collision.cpp
    sim/collision2.cpp
    sim/physics.cpp
    sim/step.cpp
    sim/rotation.cpp
    sim/slopes.cpp
    sim/world.cpp
    sim/recording.cpp
    sim/robust.cpp
    sim/search.cpp
    sim/search_backoff.cpp
    sim/search_causes.cpp
    sim/search_costs.cpp
    sim/search_debt.cpp
    sim/search_expand.cpp
    sim/search_layer.cpp
    sim/search_maps.cpp
    sim/search_restart.cpp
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
    src/ui/menu.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE src)

# RelWithDebInfo passes /Ob1, which inlines only functions marked inline; the last /Ob wins
if (MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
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

option(LAPLACE_PGO "Use the bundled Clang PGO profile (bit-exact; profile is ignored by non-Clang compilers)" ON)
if (LAPLACE_PGO AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(LAPLACE_PGO_PROFILE "${CMAKE_CURRENT_SOURCE_DIR}/tools/pgo/laplace.profdata" CACHE FILEPATH "PGO profile for -fprofile-instr-use")
    if (EXISTS "${LAPLACE_PGO_PROFILE}")
        if (CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
            set(_lap_pgo_flags "/clang:-fprofile-instr-use=${LAPLACE_PGO_PROFILE}" /clang:-Wno-profile-instr-unprofiled /clang:-Wno-profile-instr-out-of-date)
        else()
            set(_lap_pgo_flags "-fprofile-instr-use=${LAPLACE_PGO_PROFILE}" -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
        endif()
        # A profile written by a different LLVM profile format version makes Clang
        # error out; probe first so a future compiler update only drops PGO.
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

option(LAPLACE_LTO "Enable thin LTO when the compiler supports it" ON)
if (LAPLACE_LTO AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT _lap_ipo_supported OUTPUT _lap_ipo_error LANGUAGES CXX)
    if (_lap_ipo_supported)
        set_target_properties(${PROJECT_NAME} PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
        message(STATUS "Laplace: LTO enabled")
    else()
        message(WARNING "Laplace: LTO unavailable (${_lap_ipo_error}); building without LTO")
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
