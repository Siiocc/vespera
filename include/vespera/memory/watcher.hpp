#pragma once
// Vespera - per-frame memory change monitor (Game Thread, allocation-free poll).

#include "vespera/memory/accessor.hpp"
#include "vespera/memory/pointer_chain.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace vespera::memory {

using WatchId = uint32_t;
inline constexpr WatchId kInvalidWatchId = 0;
inline constexpr std::size_t kMaxWatchBytes = 1u << 20; // per-watch value size cap

using WatchCallback = std::function<void(WatchId id, std::span<const std::byte> old_val, std::span<const std::byte> new_val)>;

// Not thread-safe: add/remove/poll must all run on the same (game) thread.
// The first successful read of a watch establishes its baseline without a
// callback; afterwards the callback fires exactly when the bytes differ from
// the last observed value. Failed reads (chain broken) are skipped and keep the
// previous baseline. poll() never throws, and performs no heap allocation on
// frames where every chain resolves (buffers are sized in add_watch); a frame
// on which a chain is broken may allocate the transient error message.
// Callbacks may call add_watch/remove_watch; such changes apply after the
// current poll pass.
class MemoryWatcher {
public:
    explicit MemoryWatcher(const IMemoryAccessor& accessor);
    ~MemoryWatcher();
    MemoryWatcher(const MemoryWatcher&) = delete;
    MemoryWatcher& operator=(const MemoryWatcher&) = delete;
    MemoryWatcher(MemoryWatcher&&) = delete;
    MemoryWatcher& operator=(MemoryWatcher&&) = delete;

    // Returns kInvalidWatchId when value_size is 0 or > kMaxWatchBytes, cb is
    // empty, or allocation fails. Never throws.
    [[nodiscard]] WatchId add_watch(PointerChain chain, std::size_t value_size, WatchCallback cb);
    bool remove_watch(WatchId id);
    void poll() noexcept; // call on the Game Thread

    [[nodiscard]] std::size_t size() const noexcept;

private:
    void apply_deferred() noexcept;

    const IMemoryAccessor& accessor_;
    struct Entry;
    std::vector<Entry> entries_;
    std::vector<Entry> pending_adds_;
    WatchId next_id_{1};
    bool polling_{false};
    bool has_removed_{false};
};

} // namespace vespera::memory
