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
