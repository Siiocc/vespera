# memory_hook_bench: M1 probe micro-benchmarks (pattern scan kernels,
# PointerChain::resolve, MemoryWatcher::poll) -> memory_hook_bench.csv
add_executable(memory_hook_bench main.cpp)
target_link_libraries(memory_hook_bench PRIVATE vespera::core vespera::compile_options)
set_target_properties(memory_hook_bench PROPERTIES FOLDER "vespera/examples")
vespera_put_in_bin(memory_hook_bench)
