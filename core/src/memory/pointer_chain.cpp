#include "vespera/memory/pointer_chain.hpp"

#include "win_memory_util.hpp"

#include <string>
#include <utility>

namespace vespera::memory {

PointerChain::PointerChain(std::string module_name, std::ptrdiff_t base_offset, std::vector<std::ptrdiff_t> offsets)
    : module_name_(std::move(module_name)),
      base_offset_(base_offset),
      offsets_(std::move(offsets)),
      module_relative_(true) {}

PointerChain::PointerChain(Address absolute_base, std::vector<std::ptrdiff_t> offsets)
    : static_base_(absolute_base), offsets_(std::move(offsets)), module_relative_(false) {}

PointerChain::PointerChain(const PointerChain& other)
    : module_name_(other.module_name_),
      static_base_(other.static_base_),
      base_offset_(other.base_offset_),
      offsets_(other.offsets_),
      module_relative_(other.module_relative_),
      cached_module_base_(other.cached_module_base_.load(std::memory_order_relaxed)) {}

PointerChain::PointerChain(PointerChain&& other) noexcept
    : module_name_(std::move(other.module_name_)),
      static_base_(other.static_base_),
      base_offset_(other.base_offset_),
      offsets_(std::move(other.offsets_)),
      module_relative_(other.module_relative_),
      cached_module_base_(other.cached_module_base_.load(std::memory_order_relaxed)) {}

PointerChain& PointerChain::operator=(const PointerChain& other) {
    if (this != &other) {
        module_name_ = other.module_name_;
        static_base_ = other.static_base_;
        base_offset_ = other.base_offset_;
        offsets_ = other.offsets_;
        module_relative_ = other.module_relative_;
        cached_module_base_.store(other.cached_module_base_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    return *this;
}

PointerChain& PointerChain::operator=(PointerChain&& other) noexcept {
    if (this != &other) {
        module_name_ = std::move(other.module_name_);
        static_base_ = other.static_base_;
        base_offset_ = other.base_offset_;
        offsets_ = std::move(other.offsets_);
        module_relative_ = other.module_relative_;
        cached_module_base_.store(other.cached_module_base_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    return *this;
}

void PointerChain::invalidate_cache() noexcept {
    cached_module_base_.store(0, std::memory_order_relaxed);
}

Result<Address> PointerChain::walk(const IMemoryAccessor& accessor, Address base) const {
    Address addr = base;
    const std::size_t levels = offsets_.size();
    for (std::size_t level = 0; level < levels; ++level) {
        auto ptr = accessor.read<Address>(addr);
        if (!ptr) {
            return ptr.error(); // AccessDenied / NullPointerDereference from the accessor
        }
        const Address value = ptr.value();
        if (value < detail::kNullPageLimit) {
            return make_error(ErrorCode::NullPointerDereference, "null pointer in chain");
        }
        if (value > detail::kMaxUserAddress) {
            return make_error(ErrorCode::AccessDenied, "non-canonical pointer in chain");
        }
        addr = value + static_cast<Address>(offsets_[level]);
    }
    return addr;
}

Result<Address> PointerChain::resolve(const IMemoryAccessor& accessor) const {
    if (!module_relative_) {
        if (offsets_.empty()) {
            return static_base_;
        }
        return walk(accessor, static_base_);
    }

    Address module_base = cached_module_base_.load(std::memory_order_relaxed);
    const bool from_cache = module_base != 0;
    if (!from_cache) {
        auto looked_up = accessor.get_module_base(module_name_);
        if (!looked_up) {
            return looked_up.error();
        }
        module_base = looked_up.value();
        cached_module_base_.store(module_base, std::memory_order_relaxed);
    }

    const Address base = module_base + static_cast<Address>(base_offset_);
    if (offsets_.empty()) {
        return base;
    }
    auto result = walk(accessor, base);
    if (!result && from_cache) {
        // The very first read (the static base slot) failing suggests the module
        // was unloaded / relocated: refresh the cached base once and retry.
        auto probe = accessor.read<Address>(base);
        if (!probe) {
            cached_module_base_.store(0, std::memory_order_relaxed);
            auto looked_up = accessor.get_module_base(module_name_);
            if (looked_up && looked_up.value() != module_base) {
                cached_module_base_.store(looked_up.value(), std::memory_order_relaxed);
                return walk(accessor, looked_up.value() + static_cast<Address>(base_offset_));
            }
            if (looked_up) {
                cached_module_base_.store(looked_up.value(), std::memory_order_relaxed);
            }
        }
    }
    return result;
}

} // namespace vespera::memory
