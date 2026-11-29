#include "vespera/memory/probe_set.hpp"

#include <algorithm>
#include <utility>

namespace vespera::memory {

AddressProbeSet::AddressProbeSet(std::vector<Address> addresses, uint32_t max_consecutive_failures)
    : max_failures_(max_consecutive_failures) {
    entries_.reserve(addresses.size());
    active_.reserve(addresses.size());
    for (Address a : addresses) {
        active_.push_back(entries_.size());
        entries_.push_back(Entry{a, 0, false});
    }
}

AddressProbeSet::Round AddressProbeSet::read_round(const IMemoryAccessor& memory, std::size_t reads) {
    Round round;
    std::vector<std::size_t> to_retire; // applied after the round: keeps the rotation stable
    // A slot whose address tripped earlier in this round goes to the next live
    // address, so a round keeps `reads` reads while any address is active.
    const std::size_t max_steps = active_.size() * (reads + 1);
    for (std::size_t step = 0; round.reads < reads && step < max_steps && !active_.empty(); ++step) {
        const std::size_t idx = active_[(cursor_ + step) % active_.size()];
        Entry& e = entries_[idx];
        if (e.retired) continue; // tripped earlier in this round
        ++round.reads;
        if (auto v = memory.read<uint64_t>(e.address)) {
            round.checksum ^= *v;
            e.consecutive_failures = 0;
            continue;
        }
        ++round.failures;
        ++failures_;
        ++e.consecutive_failures;
        if (max_failures_ != 0 && e.consecutive_failures >= max_failures_) {
            e.retired = true;
            to_retire.push_back(idx);
        }
    }
    if (!to_retire.empty()) {
        active_.erase(std::remove_if(active_.begin(), active_.end(),
                                     [&](std::size_t idx) { return entries_[idx].retired; }),
                      active_.end());
        retired_ += to_retire.size();
        round.retired_now = to_retire.size();
    }
    cursor_ = active_.empty() ? 0 : (cursor_ + 1) % active_.size();
    return round;
}

} // namespace vespera::memory
