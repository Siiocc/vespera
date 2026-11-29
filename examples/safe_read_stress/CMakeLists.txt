# safe_read_stress: two controlled experiments on the safe-read path.
#   --mode guard : concurrent PAGE_GUARD tripwire race   -> guard_race_stress.csv
#   --mode vq    : VirtualQuery cost drivers (VAD count vs. resident run length) -> virtualquery_cost_sweep.csv
add_executable(safe_read_stress main.cpp seh_probe.c)
target_link_libraries(safe_read_stress PRIVATE vespera::core vespera::compile_options)
set_target_properties(safe_read_stress PROPERTIES FOLDER "vespera/examples")
vespera_put_in_bin(safe_read_stress)
