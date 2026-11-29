include(Catch)

function(vespera_add_test name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE vespera::core vespera::compile_options Catch2::Catch2WithMain)
    set_target_properties(${name} PROPERTIES FOLDER "vespera/tests")
    if(MSVC)
        # Keep hook targets as real, separately addressable functions:
        # no identical-COMDAT folding and no incremental-link jump thunks.
        target_link_options(${name} PRIVATE /OPT:NOICF /INCREMENTAL:NO)
    endif()
    catch_discover_tests(${name}
        DISCOVERY_MODE PRE_TEST
        PROPERTIES TIMEOUT 120)
endfunction()

vespera_add_test(test_memory test_memory.cpp)
# Hook targets in a separate module (see fixtures/hook_targets.cpp).
add_library(vespera_test_targets SHARED fixtures/hook_targets.cpp)
target_link_libraries(vespera_test_targets PRIVATE vespera::compile_options)
set_target_properties(vespera_test_targets PROPERTIES FOLDER "vespera/tests")
if(MSVC)
    target_link_options(vespera_test_targets PRIVATE /OPT:NOICF /INCREMENTAL:NO)
endif()

vespera_add_test(test_hook   test_hook.cpp)
target_link_libraries(test_hook PRIVATE vespera_test_targets)

vespera_add_test(test_net    test_net.cpp)
target_link_libraries(test_net PRIVATE vespera::net_enet)

# --- M3: script / sync ------------------------------------------------------
# Sample IGameAdapter plugin DLLs (v1, v2 and a wrong-ABI variant).
function(vespera_add_sample_plugin target output_name)
    add_library(${target} SHARED fixtures/sample_plugin.cpp fixtures/sample_host_block.hpp)
    target_link_libraries(${target} PRIVATE vespera::core vespera::compile_options)
    target_compile_definitions(${target} PRIVATE ${ARGN})
    set_target_properties(${target} PROPERTIES OUTPUT_NAME ${output_name} FOLDER "vespera/tests")
endfunction()
vespera_add_sample_plugin(vespera_sample_plugin        sample_plugin        VESPERA_SAMPLE_VERSION=1)
vespera_add_sample_plugin(vespera_sample_plugin_v2     sample_plugin_v2     VESPERA_SAMPLE_VERSION=2)
vespera_add_sample_plugin(vespera_sample_plugin_badabi sample_plugin_badabi VESPERA_SAMPLE_VERSION=1 VESPERA_SAMPLE_BAD_ABI)

vespera_add_test(test_script_sync test_script_sync.cpp)
target_compile_definitions(test_script_sync PRIVATE
    VESPERA_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
target_include_directories(test_script_sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
# Plugins are loaded at runtime from the test executable's directory.
add_dependencies(test_script_sync vespera_sample_plugin vespera_sample_plugin_v2 vespera_sample_plugin_badabi
                 vespera_test_targets)

# --- M4: runtime / frame hosts ------------------------------------------------
vespera_add_test(test_runtime test_runtime.cpp)
target_link_libraries(test_runtime PRIVATE vespera::net_enet vespera::hook_render vespera_test_targets d3d11 d3d12 dxgi opengl32 gdi32)
# M6: ue5_probe plugin (loaded by path) + its Lua equivalent (read from the source tree).
add_dependencies(test_runtime ue5_probe)
target_compile_definitions(test_runtime PRIVATE
    VESPERA_UE5_PROBE_DLL="$<TARGET_FILE:ue5_probe>"
    VESPERA_PLUGINS_SOURCE_DIR="${PROJECT_SOURCE_DIR}/plugins")
