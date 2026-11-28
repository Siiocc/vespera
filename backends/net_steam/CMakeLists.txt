# vespera_net_steam: Steamworks P2P transport backend (only added when
# FindSteamworks located an SDK; see the root CMakeLists.txt).
add_library(vespera_net_steam STATIC
    src/steam_p2p_transport.cpp
    include/vespera/net/steam_p2p_transport.hpp)
add_library(vespera::net_steam ALIAS vespera_net_steam)

target_include_directories(vespera_net_steam PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(vespera_net_steam
    PUBLIC  vespera::core Steamworks::Steamworks
    PRIVATE vespera::compile_options)
target_compile_definitions(vespera_net_steam INTERFACE VESPERA_HAS_STEAM=1)
set_target_properties(vespera_net_steam PROPERTIES FOLDER "vespera/backends")

# Copies steam_api64.dll next to an executable that links the Steam backend.
function(vespera_copy_steam_runtime target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${Steamworks_DLL}" "$<TARGET_FILE_DIR:${target}>"
        VERBATIM)
endfunction()
