# FindSteamworks.cmake - optional Steamworks SDK detection.
#
# Input (first match wins):
#   -DSTEAMWORKS_SDK_DIR=<sdk root>   CMake cache variable
#   STEAMWORKS_SDK_DIR=<sdk root>     environment variable
# <sdk root> is the folder that contains public/steam/steam_api.h and
# redistributable_bin/win64/steam_api64.{lib,dll} (the "sdk" folder of the
# official Steamworks SDK zip).
#
# Output:
#   Steamworks_FOUND, Steamworks_INCLUDE_DIR, Steamworks_LIBRARY, Steamworks_DLL
#   Steamworks::Steamworks  IMPORTED SHARED target
#
# Never fails the configure step: a missing SDK just leaves Steamworks_FOUND
# false (the caller then disables the Steam backend).

set(STEAMWORKS_SDK_DIR "${STEAMWORKS_SDK_DIR}" CACHE PATH "Steamworks SDK root (contains public/ and redistributable_bin/)")
if(NOT STEAMWORKS_SDK_DIR AND DEFINED ENV{STEAMWORKS_SDK_DIR})
    file(TO_CMAKE_PATH "$ENV{STEAMWORKS_SDK_DIR}" _vsp_steam_env)
    set(STEAMWORKS_SDK_DIR "${_vsp_steam_env}" CACHE PATH "Steamworks SDK root" FORCE)
endif()

set(Steamworks_FOUND FALSE)
if(STEAMWORKS_SDK_DIR)
    find_path(Steamworks_INCLUDE_DIR
        NAMES steam/steam_api.h
        PATHS "${STEAMWORKS_SDK_DIR}/public" "${STEAMWORKS_SDK_DIR}/sdk/public"
        NO_DEFAULT_PATH)
    find_library(Steamworks_LIBRARY
        NAMES steam_api64
        PATHS "${STEAMWORKS_SDK_DIR}/redistributable_bin/win64" "${STEAMWORKS_SDK_DIR}/sdk/redistributable_bin/win64"
        NO_DEFAULT_PATH)
    find_file(Steamworks_DLL
        NAMES steam_api64.dll
        PATHS "${STEAMWORKS_SDK_DIR}/redistributable_bin/win64" "${STEAMWORKS_SDK_DIR}/sdk/redistributable_bin/win64"
        NO_DEFAULT_PATH)
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(Steamworks
    REQUIRED_VARS Steamworks_INCLUDE_DIR Steamworks_LIBRARY Steamworks_DLL
    NAME_MISMATCHED)

if(Steamworks_FOUND AND NOT TARGET Steamworks::Steamworks)
    add_library(Steamworks::Steamworks SHARED IMPORTED)
    set_target_properties(Steamworks::Steamworks PROPERTIES
        IMPORTED_IMPLIB "${Steamworks_LIBRARY}"
        IMPORTED_LOCATION "${Steamworks_DLL}"
        INTERFACE_INCLUDE_DIRECTORIES "${Steamworks_INCLUDE_DIR}"
        INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${Steamworks_INCLUDE_DIR}")
endif()

mark_as_advanced(Steamworks_INCLUDE_DIR Steamworks_LIBRARY Steamworks_DLL)
