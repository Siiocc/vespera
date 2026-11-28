#pragma once
// Private per-HookManager registry. Shared (shared_ptr) between the manager
// and every handle it created, so handles may safely outlive the manager.

#include "vespera/hook/hook_handle.hpp"
#include "vespera/memory/types.hpp"

#include <cstddef>
#include <mutex>
#include <unordered_set>

namespace vespera::hook::detail {

struct HookRegistry {
    // Serializes every VirtualProtect -> write -> VirtualProtect sequence issued
    // by this manager so concurrent hooks on one page cannot corrupt the saved
    // protection.
    std::mutex mutex;
    std::unordered_set<memory::Address> owned; // inline targets and vtable slot addresses

    [[nodiscard]] bool try_claim(memory::Address key) {
        std::lock_guard lock(mutex);
        return owned.insert(key).second;
    }
    void release(memory::Address key) noexcept {
        std::lock_guard lock(mutex);
        owned.erase(key);
    }
    [[nodiscard]] std::size_t size() noexcept {
        std::lock_guard lock(mutex);
        return owned.size();
    }
};

} // namespace vespera::hook::detail
