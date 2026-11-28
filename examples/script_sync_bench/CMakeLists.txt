# Native benchmark adapter: same sample plugin source as the tests.
add_library(script_bench_adapter SHARED
    ${PROJECT_SOURCE_DIR}/tests/fixtures/sample_plugin.cpp
    ${PROJECT_SOURCE_DIR}/tests/fixtures/sample_host_block.hpp)
target_link_libraries(script_bench_adapter PRIVATE vespera::core vespera::compile_options)
target_compile_definitions(script_bench_adapter PRIVATE VESPERA_SAMPLE_VERSION=1)
set_target_properties(script_bench_adapter PROPERTIES FOLDER "vespera/examples")

add_executable(script_sync_bench main.cpp)
target_include_directories(script_sync_bench PRIVATE ${PROJECT_SOURCE_DIR}/tests/fixtures)
target_link_libraries(script_sync_bench PRIVATE vespera::core vespera::compile_options)
add_dependencies(script_sync_bench script_bench_adapter)
set_target_properties(script_sync_bench PROPERTIES FOLDER "vespera/examples")
