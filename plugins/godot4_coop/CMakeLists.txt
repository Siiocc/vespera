# godot4_coop.lua: Lua co-op adapter for an unmodified Godot_v4.3-stable_win64.exe
# (pointer chains recovered by Paper 1 / mem-pointer-lab). Copied next to the
# runtime binaries: bin/<Config>/godot4_coop.lua
add_custom_target(godot4_coop ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${VESPERA_BIN_DIR}/$<CONFIG>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/godot4_coop.lua" "${VESPERA_BIN_DIR}/$<CONFIG>/godot4_coop.lua"
    SOURCES godot4_coop.lua
    VERBATIM)
set_target_properties(godot4_coop PROPERTIES FOLDER "vespera/plugins")
