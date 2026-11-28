# dummy_coop: co-op adapter for examples/dummy_game in two equivalent forms:
#   dummy_coop.dll  - native IGameAdapter plugin (HotReloadPluginLoader)
#   dummy_coop.lua  - LuaScriptHost script (copied next to the binaries)
add_library(dummy_coop SHARED dummy_coop.cpp)
target_link_libraries(dummy_coop PRIVATE vespera::core vespera::compile_options)
set_target_properties(dummy_coop PROPERTIES FOLDER "vespera/plugins")
vespera_put_in_bin(dummy_coop)
add_custom_command(TARGET dummy_coop POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/dummy_coop.lua" "$<TARGET_FILE_DIR:dummy_coop>/dummy_coop.lua"
    VERBATIM)
