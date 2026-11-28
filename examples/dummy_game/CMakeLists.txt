# dummy_game.exe: 60 Hz console co-op test target (M4). Exports
# dummy_game_tick() so GenericTickHost can hook it; /OPT:NOICF and
# /INCREMENTAL:NO keep it a real, separately addressable function body.
add_executable(dummy_game main.cpp)
target_link_libraries(dummy_game PRIVATE vespera::compile_options winmm)
set_target_properties(dummy_game PROPERTIES FOLDER "vespera/examples")
if(MSVC)
    target_link_options(dummy_game PRIVATE /OPT:NOICF /INCREMENTAL:NO)
endif()
vespera_put_in_bin(dummy_game)
