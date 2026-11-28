# Vespera third-party dependencies (FetchContent, pinned tags).
#
# M1 scope: safetyhook (+ Zydis/Zycore), spdlog, Catch2 v3.
# M2 scope: enet. Steamworks is an optional local SDK (cmake/FindSteamworks.cmake).
# Later milestones add lua / sol2 here.

include(FetchContent)

set(FETCHCONTENT_QUIET OFF)

# --- Zydis (disassembler used by safetyhook) -------------------------------
# Declared before safetyhook so our pinned declaration wins (first declare
# of a name takes precedence in FetchContent).
set(ZYDIS_BUILD_TOOLS    OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_DOXYGEN  OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
FetchContent_Declare(Zydis
    GIT_REPOSITORY https://github.com/zyantific/zydis.git
    GIT_TAG        v4.1.0
    GIT_SHALLOW    ON
    SYSTEM
    EXCLUDE_FROM_ALL)

# --- safetyhook ------------------------------------------------------------
set(SAFETYHOOK_FETCH_ZYDIS    ON  CACHE BOOL "" FORCE)
set(SAFETYHOOK_BUILD_TEST     OFF CACHE BOOL "" FORCE)
set(SAFETYHOOK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SAFETYHOOK_BUILD_DOCS     OFF CACHE BOOL "" FORCE)
FetchContent_Declare(safetyhook
    GIT_REPOSITORY https://github.com/cursey/safetyhook.git
    GIT_TAG        v0.7.0
    GIT_SHALLOW    ON
    SYSTEM
    EXCLUDE_FROM_ALL)

# --- spdlog ----------------------------------------------------------------
set(SPDLOG_BUILD_SHARED   OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE  OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL        OFF CACHE BOOL "" FORCE)
set(SPDLOG_ENABLE_PCH     OFF CACHE BOOL "" FORCE)
set(SPDLOG_WCHAR_FILENAMES ON CACHE BOOL "" FORCE)
FetchContent_Declare(spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.15.3
    GIT_SHALLOW    ON
    SYSTEM
    EXCLUDE_FROM_ALL)

# --- ENet (M2: UDP transport backend) ---------------------------------------
# Built with its own default flags: vespera::compile_options (/W4 /WX) is never
# attached to the third-party `enet` target.
FetchContent_Declare(enet
    GIT_REPOSITORY https://github.com/lsalzman/enet.git
    GIT_TAG        v1.3.18
    GIT_SHALLOW    ON
    SYSTEM
    EXCLUDE_FROM_ALL)

FetchContent_MakeAvailable(Zydis safetyhook spdlog enet)

if(TARGET enet)
    # Upstream uses directory-scoped include_directories(); publish the header
    # path as a SYSTEM usage requirement so /external:W0 covers <enet/enet.h>.
    target_include_directories(enet SYSTEM INTERFACE "${enet_SOURCE_DIR}/include")
    if(WIN32)
        target_link_libraries(enet INTERFACE ws2_32 winmm)
    endif()
    set_target_properties(enet PROPERTIES FOLDER "third_party")
    if(MSVC)
        # Upstream C sources trip C5287 / C4996 (deprecated gethostbyname) on
        # current MSVC. Third-party code: keep its build quiet, never /WX.
        target_compile_options(enet PRIVATE /w)
        target_compile_definitions(enet PRIVATE _WINSOCK_DEPRECATED_NO_WARNINGS _CRT_SECURE_NO_WARNINGS)
    endif()
endif()

# --- Catch2 v3 (tests only) -------------------------------------------------
if(VESPERA_BUILD_TESTS)
    set(CATCH_INSTALL_DOCS   OFF CACHE BOOL "" FORCE)
    set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(Catch2
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG        v3.9.1
        GIT_SHALLOW    ON
        SYSTEM
        EXCLUDE_FROM_ALL)
    FetchContent_MakeAvailable(Catch2)
    list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
endif()
