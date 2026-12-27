cmake_minimum_required(VERSION 3.21)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

project(AptBatchExporter VERSION 0.1.0)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)

add_library(${PROJECT_NAME} SHARED
    main.cpp
    ${REPO_ROOT}/src/log.cpp
    ${REPO_ROOT}/src/world_export.cpp
    ${REPO_ROOT}/sim/world.cpp
    ${REPO_ROOT}/sim/triggers.cpp
    ${REPO_ROOT}/sim/triggers_analyze.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE ${REPO_ROOT}/src ${REPO_ROOT}/sim)

if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if (CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        target_compile_options(${PROJECT_NAME} PRIVATE /clang:-ffp-contract=off /clang:-fno-fast-math)
    else()
        target_compile_options(${PROJECT_NAME} PRIVATE -ffp-contract=off -fno-fast-math)
    endif()
endif()

if (NOT DEFINED ENV{GEODE_SDK})
    message(FATAL_ERROR "GEODE_SDK not set")
endif()

set(SKIP_BUILDING_CODEGEN OFF)
add_subdirectory($ENV{GEODE_SDK} ${CMAKE_CURRENT_BINARY_DIR}/geode)

setup_geode_mod(${PROJECT_NAME})
