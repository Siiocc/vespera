# ue5_probe: read-only real-engine probe for an unmodified UE5 (DX11) game (M6).
#   ue5_probe.dll         - native IGameAdapter: VAD profile, SIMD prologue scan of
#                           the main image, read-cache ablation, Present frame probe
#   ue5_dx11_probe.lua    - minimal Lua equivalent of the per-frame probe (copied to bin/<Config>)
add_library(ue5_probe SHARED ue5_probe.cpp)
target_link_libraries(ue5_probe PRIVATE vespera::core vespera::compile_options)
set_target_properties(ue5_probe PROPERTIES FOLDER "vespera/plugins")
vespera_put_in_bin(ue5_probe)
add_custom_command(TARGET ue5_probe POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/ue5_dx11_probe.lua" "$<TARGET_FILE_DIR:ue5_probe>/ue5_dx11_probe.lua"
    VERBATIM)
target_sources(ue5_probe PRIVATE ue5_dx11_probe.lua)
set_source_files_properties(ue5_dx11_probe.lua PROPERTIES HEADER_FILE_ONLY TRUE)
