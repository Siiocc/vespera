# Per-game adapters (C++ IGameAdapter DLLs and Lua scripts) -> bin/<Config>/
add_subdirectory(dummy_coop)   # M4: examples/dummy_game
add_subdirectory(godot4_coop)  # M5: unmodified Godot 4.3-stable (OpenGL)
add_subdirectory(ue5_probe)    # M6: read-only probe for an unmodified UE5 game (DX11)
