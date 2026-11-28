#pragma once
// Shared between a host executable (tests / script_sync_bench) and the
// sample plugin DLL: the host exports `vespera_sample_host_block()` and the
// plugin finds it with GetProcAddress(GetModuleHandleW(nullptr), ...).

#include <cstdint>

struct SampleHostBlock {
    // Inputs (written by the host)
    uint64_t chain_base{0};     // absolute base of a 4-offset pointer chain
    int64_t offsets[4]{};
    uint32_t offset_count{0};
    uint32_t publish_key{0};    // StateSyncBus key the plugin publishes each tick
    uint32_t remote_key{0};     // key the plugin registers to receive
    uint32_t poll_watcher{0};   // 1: on_game_tick also calls MemoryWatcher::poll()

    // Outputs (written by the plugin)
    uint32_t version{0};        // VESPERA_SAMPLE_VERSION of the loaded plugin
    uint64_t attach_count{0};
    uint64_t detach_count{0};
    uint64_t ticks{0};
    int32_t last_value{0};
    int32_t remote_value{0};
    uint64_t remote_updates{0};
    uint64_t watch_hits{0};
    uint64_t resolve_failures{0};
};

using SampleHostBlockFn = SampleHostBlock* (*)();
inline constexpr const char* kSampleHostBlockExport = "vespera_sample_host_block";
