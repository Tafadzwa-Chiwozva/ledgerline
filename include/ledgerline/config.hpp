#pragma once

#include "ledgerline/price.hpp"
#include "ledgerline/types.hpp"

#include <cstdint>
#include <limits>
#include <stdexcept>

namespace ledgerline {

// The tick window is part of the book, not a hidden global. Every limit price
// must land in [minPrice, minPrice + tickCount). Order ids are dense and
// 1-based up to maxOrderId (the OUCH UserRefNum shape): lookup is an index,
// not a hash. maxOrders is the resting-order pool; it can be smaller than
// maxOrderId because most ids are not live at once.
struct BookConfig {
    Price minPrice = Price::fromRaw(0);
    std::uint32_t tickCount = 1024;
    std::uint32_t maxOrders = 4096;
    OrderId maxOrderId = 4096;
};

inline void validateConfig(const BookConfig& config) {
    if (config.tickCount == 0 || config.tickCount > (1u << 22)) {
        throw std::invalid_argument("tickCount must be in [1, 4194304]");
    }
    if (config.maxOrders == 0 || config.maxOrders > (1u << 22)) {
        throw std::invalid_argument("maxOrders must be in [1, 4194304]");
    }
    if (config.maxOrderId == 0 || config.maxOrderId > 16'000'000ull) {
        throw std::invalid_argument("maxOrderId must be in [1, 16000000]");
    }
    const auto minRaw = config.minPrice.raw();
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    if (minRaw > 0 &&
        static_cast<std::uint64_t>(config.tickCount) > static_cast<std::uint64_t>(kMax - minRaw)) {
        throw std::invalid_argument("price window overflows int64");
    }
    if (minRaw < 0) {
        const auto span = static_cast<std::int64_t>(config.tickCount);
        if (minRaw < kMin + span) {
            throw std::invalid_argument("price window overflows int64");
        }
    }
}

// True when `price` sits in the configured window. `index` is the tick offset.
[[nodiscard]] inline bool priceToIndex(const BookConfig& config, Price price,
                                       std::uint32_t& index) noexcept {
    const auto raw = price.raw();
    const auto minRaw = config.minPrice.raw();
    if (raw < minRaw) {
        return false;
    }
    const auto delta = static_cast<std::uint64_t>(raw - minRaw);
    if (delta >= config.tickCount) {
        return false;
    }
    index = static_cast<std::uint32_t>(delta);
    return true;
}

[[nodiscard]] inline Price indexToPrice(const BookConfig& config, std::uint32_t index) noexcept {
    return Price::fromRaw(config.minPrice.raw() + static_cast<Price::RawType>(index));
}

[[nodiscard]] inline BookConfig validated(BookConfig config) {
    validateConfig(config);
    return config;
}

}  // namespace ledgerline
