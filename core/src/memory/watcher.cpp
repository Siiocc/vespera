#include "vespera/memory/watcher.hpp"

#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

namespace vespera::memory {

struct MemoryWatcher::Entry {
    WatchId id{kInvalidWatchId};
    PointerChain chain;
    std::size_t size{0};
    WatchCallback callback;
    std::vector<std::byte> last;    // last observed value (valid when has_baseline)
    std::vector<std::byte> scratch; // per-poll read buffer, swapped with `last` on change
    bool has_baseline{false};
    bool removed{false};

    Entry(Entry&&) noexcept = default;
    Entry& operator=(Entry&&) noexcept = default;
    Entry(const Entry&) = delete;
    Entry& operator=(const Entry&) = delete;

    Entry(WatchId id_, PointerChain chain_, std::size_t size_, WatchCallback cb)
        : id(id_), chain(std::move(chain_)), size(size_), callback(std::move(cb)), last(size_), scratch(size_) {}
};

MemoryWatcher::MemoryWatcher(const IMemoryAccessor& accessor) : accessor_(accessor) {}

MemoryWatcher::~MemoryWatcher() = default;

WatchId MemoryWatcher::add_watch(PointerChain chain, std::size_t value_size, WatchCallback cb) {
    if (value_size == 0 || value_size > kMaxWatchBytes || !cb) {
        return kInvalidWatchId;
    }
    try {
        WatchId id = next_id_++;
        if (id == kInvalidWatchId) { // wrapped around
            id = next_id_++;
        }
        if (polling_) {
            pending_adds_.emplace_back(id, std::move(chain), value_size, std::move(cb));
        } else {
            entries_.emplace_back(id, std::move(chain), value_size, std::move(cb));
        }
        return id;
    } catch (...) {
        return kInvalidWatchId; // bad_alloc / length_error never escape
    }
}

bool MemoryWatcher::remove_watch(WatchId id) {
    if (id == kInvalidWatchId) {
        return false;
    }
    auto pending = std::find_if(pending_adds_.begin(), pending_adds_.end(), [id](const Entry& e) { return e.id == id; });
    if (pending != pending_adds_.end()) {
        pending_adds_.erase(pending);
        return true;
    }
    auto it = std::find_if(entries_.begin(), entries_.end(), [id](const Entry& e) { return e.id == id && !e.removed; });
    if (it == entries_.end()) {
        return false;
    }
    if (polling_) {
        it->removed = true; // erased after the current poll pass
        has_removed_ = true;
    } else {
        entries_.erase(it);
    }
    return true;
}

void MemoryWatcher::poll() noexcept {
    if (polling_) {
        return; // re-entrant poll() from a callback is ignored
    }
    // Resets polling_ and applies deferred add/remove even if something throws.
    struct PassGuard {
        MemoryWatcher& self;
        explicit PassGuard(MemoryWatcher& w) noexcept : self(w) { self.polling_ = true; }
        ~PassGuard() {
            self.polling_ = false;
            self.apply_deferred();
        }
        PassGuard(const PassGuard&) = delete;
        PassGuard& operator=(const PassGuard&) = delete;
    } guard(*this);

    const std::size_t count = entries_.size();
    for (std::size_t i = 0; i < count; ++i) {
        Entry& e = entries_[i]; // entries_ cannot reallocate during the pass (adds are deferred)
        if (e.removed) {
            continue;
        }
        try {
            auto addr = e.chain.resolve(accessor_);
            if (!addr) {
                continue; // chain broken this frame: keep previous baseline
            }
            if (auto rd = accessor_.read_bytes(addr.value(), std::span<std::byte>(e.scratch)); !rd) {
                continue;
            }
        } catch (...) {
            continue; // treat any failure as an unreadable frame
        }
        if (!e.has_baseline) {
            std::swap(e.last, e.scratch);
            e.has_baseline = true;
            continue;
        }
        if (std::memcmp(e.last.data(), e.scratch.data(), e.size) == 0) {
            continue;
        }
        // Swap first so the callback sees stable buffers: old = scratch, new = last.
        std::swap(e.last, e.scratch);
        try {
            e.callback(e.id, std::span<const std::byte>(e.scratch), std::span<const std::byte>(e.last));
        } catch (...) {
            // A throwing callback must not unwind into the game thread.
        }
    }
}

void MemoryWatcher::apply_deferred() noexcept {
    if (has_removed_) {
        std::erase_if(entries_, [](const Entry& e) { return e.removed; });
        has_removed_ = false;
    }
    if (pending_adds_.empty()) {
        return;
    }
    try {
        // Reserve first: after that, moving the (nothrow-movable) entries in
        // cannot fail, so no already-issued WatchId is ever lost.
        entries_.reserve(entries_.size() + pending_adds_.size());
    } catch (...) {
        return; // keep them pending; retried after the next poll pass
    }
    for (Entry& e : pending_adds_) {
        entries_.push_back(std::move(e));
    }
    pending_adds_.clear();
}

std::size_t MemoryWatcher::size() const noexcept {
    std::size_t live = pending_adds_.size();
    for (const Entry& e : entries_) {
        if (!e.removed) {
            ++live;
        }
    }
    return live;
}

} // namespace vespera::memory
