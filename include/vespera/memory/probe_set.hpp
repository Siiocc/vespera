#pragma once
// Vespera - AddressProbeSet: a round-robin set of read-only observation
// addresses with a per-address circuit breaker (M7).
//
// Each round performs `reads` read<uint64_t> calls over the active addresses,
// starting one address further than the previous round. An address that fails
// max_consecutive_failures times in a row is retired: it is never read again
// and retired_count() grows by one. A successful read resets its counter.
// max_consecutive_failures = 0 disables the breaker (every address is read
// forever; used to measure the accessor's negative cache on its own).
//
// Not thread-safe: one owner thread (e.g. the render thread) drives it.

#include "vespera/memory/accessor.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vespera::memory {

class AddressProbeSet {
public:
    struct Round {
        std::size_t reads{0};
        std::size_t failures{0};
        std::size_t retired_now{0};
        uint64_t checksum{0}; // xor of the values read (keeps the reads observable)
    };

    AddressProbeSet() = default;
    AddressProbeSet(std::vector<Address> addresses, uint32_t max_consecutive_failures);

    [[nodiscard]] Round read_round(const IMemoryAccessor& memory, std::size_t reads);

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] std::size_t active_count() const noexcept { return active_.size(); }
    [[nodiscard]] std::size_t retired_count() const noexcept { return retired_; }
    [[nodiscard]] uint64_t total_failures() const noexcept { return failures_; }
    [[nodiscard]] uint32_t max_consecutive_failures() const noexcept { return max_failures_; }
    [[nodiscard]] Address address(std::size_t i) const noexcept { return entries_[i].address; }
    [[nodiscard]] bool retired(std::size_t i) const noexcept { return entries_[i].retired; }

private:
    struct Entry {
        Address address{0};
        uint32_t consecutive_failures{0};
        bool retired{false};
    };
    std::vector<Entry> entries_;
    std::vector<std::size_t> active_; // indices into entries_
    std::size_t cursor_{0};
    std::size_t retired_{0};
    uint64_t failures_{0};
    uint32_t max_failures_{0};
};

} // namespace vespera::memory
