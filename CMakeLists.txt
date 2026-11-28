cmake_minimum_required(VERSION 3.25)

project(vespera
    VERSION 0.1.0
    DESCRIPTION "Vespera - non-intrusive memory probe & co-op injection engine (Windows x64)"
    LANGUAGES C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "Vespera targets Windows x64 only.")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Vespera requires a 64-bit (x64) toolchain.")
endif()

# ---------------------------------------------------------------------------
# Global language level: C++20 (do NOT raise to C++23 - see CLAUDE.md).
# Third-party targets that require newer standards (safetyhook -> C++23) are
# isolated in their own targets and only linked as link-only dependencies.
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

option(VESPERA_BUILD_TESTS "Build Catch2 unit tests" ON)
option(VESPERA_WARNINGS_AS_ERRORS "Treat warnings in Vespera's own targets as errors" ON)
option(VESPERA_BUILD_EXAMPLES "Build example programs (net_echo_cli)" ON)
option(VESPERA_ENABLE_STEAM "Build the Steamworks P2P backend (needs STEAMWORKS_SDK_DIR)" ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(Dependencies)

# Optional Steamworks SDK: a missing SDK disables the Steam backend for this
# configure run (normal variable shadows the cache option, so pointing
# STEAMWORKS_SDK_DIR at an SDK later re-enables it without editing the cache).
if(VESPERA_ENABLE_STEAM)
    find_package(Steamworks QUIET)
    if(Steamworks_FOUND)
        message(STATUS "Vespera: Steamworks SDK found at ${STEAMWORKS_SDK_DIR} - VESPERA_ENABLE_STEAM=ON")
    else()
        set(VESPERA_ENABLE_STEAM OFF)
        message(STATUS "Vespera: Steamworks SDK not found (set STEAMWORKS_SDK_DIR) - VESPERA_ENABLE_STEAM=OFF, skipping vespera_net_steam")
    endif()
else()
    message(STATUS "Vespera: VESPERA_ENABLE_STEAM=OFF (disabled by option)")
endif()

# ---------------------------------------------------------------------------
# Shared compile settings for every Vespera-owned target (not third-party).
# ---------------------------------------------------------------------------
add_library(vespera_compile_options INTERFACE)
add_library(vespera::compile_options ALIAS vespera_compile_options)

target_compile_definitions(vespera_compile_options INTERFACE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _WIN32_WINNT=0x0A00
    WINVER=0x0A00
    UNICODE
    _UNICODE)

if(MSVC)
    target_compile_options(vespera_compile_options INTERFACE
        /W4
        /utf-8
        /external:W0
        $<$<COMPILE_LANGUAGE:CXX>:/permissive->
        $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
        $<$<COMPILE_LANGUAGE:CXX>:/Zc:preprocessor>
        $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
        $<$<BOOL:${VESPERA_WARNINGS_AS_ERRORS}>:/WX>)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        # clang-cl: AVX2 kernels use per-function target attributes; keep the
        # baseline at SSE2 so the binary still runs on non-AVX2 CPUs.
        target_compile_options(vespera_compile_options INTERFACE -Wno-unknown-pragmas)
    endif()
endif()

# M4 deliverables (runtime DLL, injector, dummy_game, dummy_coop adapters)
# share one output directory: <build>/bin/<config>/.
set(VESPERA_BIN_DIR "${CMAKE_BINARY_DIR}/bin")
function(vespera_put_in_bin target)
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${VESPERA_BIN_DIR}"
        LIBRARY_OUTPUT_DIRECTORY "${VESPERA_BIN_DIR}"
        ARCHIVE_OUTPUT_DIRECTORY "${VESPERA_BIN_DIR}/lib")
endfunction()

add_subdirectory(core)
add_subdirectory(backends)
add_subdirectory(runtime_dll)
add_subdirectory(tools/injector)
add_subdirectory(plugins/dummy_coop)
add_subdirectory(plugins/godot4_coop)

if(VESPERA_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(VESPERA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
