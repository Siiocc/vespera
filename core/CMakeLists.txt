# ---------------------------------------------------------------------------
# vespera_hook_safetyhook (internal): the ONLY target compiled as C++23, because
# SafetyHook's public headers require <expected>. It exposes a plain C++20
# compatible facade (backend_safetyhook.hpp). vespera_core links it PRIVATE, so
# SafetyHook's cxx_std_23 usage requirement is link-only and never reaches
# vespera_core or its consumers (they stay on /std:c++20).
# ---------------------------------------------------------------------------
add_library(vespera_hook_safetyhook STATIC
    src/hook/backend_safetyhook.cpp
    src/hook/backend_safetyhook.hpp)
set_target_properties(vespera_hook_safetyhook PROPERTIES
    CXX_STANDARD 23
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    FOLDER "vespera/internal")
target_link_libraries(vespera_hook_safetyhook PRIVATE safetyhook::safetyhook vespera::compile_options)

# ---------------------------------------------------------------------------
# vespera_core: static library (no DLL entry point), linked directly by tests.
# ---------------------------------------------------------------------------
add_library(vespera_core STATIC
    src/log.cpp
    src/runtime.cpp
    src/common/seh_guard.c
    src/common/seh_guard.h
    src/memory/win_memory_util.hpp
    src/memory/accessor_local.cpp
    src/memory/probe_set.cpp
    src/memory/accessor_external.cpp
    src/memory/scanner_simd.cpp
    src/memory/pointer_chain.cpp
    src/memory/watcher.cpp
    src/hook/hook_registry.hpp
    src/hook/thread_freeze.hpp
    src/hook/thread_freeze.cpp
    src/hook/hook_manager.cpp
    src/net/metrics.cpp
    src/net/transport_loopback.cpp
    src/net/net_bridge.cpp
    src/net/sync_bus.cpp
    src/script/plugin_loader.cpp
    src/script/lua_host.cpp

    ${PROJECT_SOURCE_DIR}/include/vespera/core/result.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/core/spsc_queue.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/core/log.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/core/runtime.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/memory/types.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/memory/accessor.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/memory/scanner.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/memory/pointer_chain.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/memory/watcher.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/hook/hook_handle.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/hook/hook_manager.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/hook/frame_loop.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/net/types.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/net/metrics.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/net/transport.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/net/loopback_transport.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/net/net_bridge.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/net/sync_bus.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/script/game_adapter.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/script/plugin_loader.hpp
    ${PROJECT_SOURCE_DIR}/include/vespera/script/lua_host.hpp)
add_library(vespera::core ALIAS vespera_core)

target_include_directories(vespera_core PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>)
target_compile_features(vespera_core PUBLIC cxx_std_20)
target_link_libraries(vespera_core
    PUBLIC  spdlog::spdlog
    PRIVATE vespera_hook_safetyhook vespera::sol2 vespera::compile_options)
set_target_properties(vespera_core PROPERTIES FOLDER "vespera")
# sol2 is heavy: give lua_host.cpp big-object support.
if(MSVC)
    set_source_files_properties(src/script/lua_host.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()
