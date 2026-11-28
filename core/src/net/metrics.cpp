#include "vespera/net/metrics.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <new>
#include <vector>

namespace vespera::net {
namespace {

constexpr std::size_t kMaxSamplerCapacity = std::size_t{1} << 24;

double nearest_rank(const double* sorted, std::size_t n, double percentile) noexcept {
    // Nearest-rank: smallest value with at least p% of samples <= it.
    const double rank = std::ceil(percentile / 100.0 * static_cast<double>(n));
    std::size_t idx = rank < 1.0 ? 0 : static_cast<std::size_t>(rank) - 1;
    if (idx >= n) idx = n - 1;
    return sorted[idx];
}

} // namespace

LatencySampler::LatencySampler(std::size_t capacity)
    : capacity_(std::clamp<std::size_t>(capacity, 1, kMaxSamplerCapacity)),
      slots_(std::make_unique<std::atomic<uint64_t>[]>(capacity_)) {}

void LatencySampler::record(double microseconds) noexcept {
    if (!(microseconds >= 0.0)) microseconds = 0.0; // also maps NaN to 0
    const uint64_t n = count_.load(std::memory_order_relaxed);
    slots_[static_cast<std::size_t>(n % capacity_)].store(std::bit_cast<uint64_t>(microseconds),
                                                          std::memory_order_relaxed);
    count_.store(n + 1, std::memory_order_release);
}

LatencySummary LatencySampler::summarize() const noexcept {
    LatencySummary out;
    const uint64_t total = count_.load(std::memory_order_acquire);
    out.sample_count = total;
    const std::size_t n = static_cast<std::size_t>(std::min<uint64_t>(total, capacity_));
    if (n == 0) return out;
    std::vector<double> copy;
    try {
        copy.resize(n);
    } catch (...) {
        return out;
    }
    for (std::size_t i = 0; i < n; ++i) {
        copy[i] = std::bit_cast<double>(slots_[i].load(std::memory_order_relaxed));
    }
    LatencySummary s = summarize_samples(copy.data(), n);
    s.sample_count = total;
    return s;
}

void LatencySampler::reset() noexcept {
    count_.store(0, std::memory_order_release);
}

LatencySummary summarize_samples(double* samples, std::size_t count) noexcept {
    LatencySummary out;
    out.sample_count = count;
    if (samples == nullptr || count == 0) return out;
    std::sort(samples, samples + count);
    out.p50_us = nearest_rank(samples, count, 50.0);
    out.p95_us = nearest_rank(samples, count, 95.0);
    out.p99_us = nearest_rank(samples, count, 99.0);
    out.max_us = samples[count - 1];
    return out;
}

} // namespace vespera::net
