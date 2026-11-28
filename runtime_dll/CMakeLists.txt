# vespera_runtime.dll: the injectable carrier. DllMain only spawns the
# bootstrap thread; everything else lives in RuntimeContext (vespera_core).
add_library(vespera_runtime SHARED src/dll_main.cpp)
target_link_libraries(vespera_runtime PRIVATE
    vespera::core vespera::net_enet vespera::hook_render vespera::compile_options)
if(TARGET vespera::net_steam)
    target_link_libraries(vespera_runtime PRIVATE vespera::net_steam)
    vespera_copy_steam_runtime(vespera_runtime)
endif()
set_target_properties(vespera_runtime PROPERTIES OUTPUT_NAME vespera_runtime FOLDER "vespera")
vespera_put_in_bin(vespera_runtime)
