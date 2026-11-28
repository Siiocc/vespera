# Vespera third-party dependencies (FetchContent, pinned tags).
#
# M1 scope: safetyhook (+ Zydis/Zycore), spdlog, Catch2 v3.
# M2 scope: enet. M3 scope: lua 5.4.7 + sol2 v3.5.0. Steamworks is an optional local SDK (cmake/FindSteamworks.cmake).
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

# --- Lua 5.4.7 (M3: script host) --------------------------------------------
# The official tarball has no CMakeLists.txt (MakeAvailable then only
# downloads): its library sources are built into `lua_static` here.
# Third-party ANSI C: never gets vespera::compile_options.
FetchContent_Declare(lua
    URL      https://www.lua.org/ftp/lua-5.4.7.tar.gz
    URL_HASH SHA256=9fbf5e28ef86c69858f6d3d34eccc32e911c1a28b4120ff3e84aaa70cfbf1e30
    DOWNLOAD_EXTRACT_TIMESTAMP ON)

# --- sol2 v3.5.0 (M3: C++ <-> Lua binding, header-only) ---------------------
# SOURCE_SUBDIR points at a folder without CMakeLists.txt so sol2's own CMake
# project (and its bundled Lua build) is never added; we wrap the headers.
FetchContent_Declare(sol2
    GIT_REPOSITORY https://github.com/ThePhD/sol2.git
    GIT_TAG        v3.5.0
    GIT_SHALLOW    ON
    SOURCE_SUBDIR  _vespera_headers_only_)

FetchContent_MakeAvailable(lua sol2)

file(GLOB _vsp_lua_sources CONFIGURE_DEPENDS "${lua_SOURCE_DIR}/src/*.c")
list(FILTER _vsp_lua_sources EXCLUDE REGEX "/(lua|luac|onelua)\.c$")
add_library(lua_static STATIC ${_vsp_lua_sources})
target_include_directories(lua_static PRIVATE "${lua_SOURCE_DIR}/src")
set_target_properties(lua_static PROPERTIES
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${lua_SOURCE_DIR}/src"
    INTERFACE_INCLUDE_DIRECTORIES "${lua_SOURCE_DIR}/src"
    FOLDER "third_party")
if(MSVC)
    target_compile_options(lua_static PRIVATE /w)
    target_compile_definitions(lua_static PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

add_library(vespera_sol2 INTERFACE)
add_library(vespera::sol2 ALIAS vespera_sol2)
target_include_directories(vespera_sol2 SYSTEM INTERFACE "${sol2_SOURCE_DIR}/include")
target_compile_definitions(vespera_sol2 INTERFACE SOL_ALL_SAFETIES_ON=1)
target_link_libraries(vespera_sol2 INTERFACE lua_static)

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
