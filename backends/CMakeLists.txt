add_subdirectory(net_enet)

if(VESPERA_ENABLE_STEAM)
    add_subdirectory(net_steam)
endif()

add_subdirectory(hook_render)
