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

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(Dependencies)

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

add_subdirectory(core)

if(VESPERA_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
