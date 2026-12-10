#pragma once

#include <cstdint>
#include <limits>
#include <type_traits>

namespace ledgerline {

using OrderId = std::uint64_t;
using Quantity = std::uint64_t;
using Timestamp = std::uint64_t;

constexpr OrderId INVALID_ORDER_ID = 0;
constexpr Quantity MAX_QUANTITY = std::numeric_limits<Quantity>::max();

enum class Side : std::uint8_t { Buy = 0, Ask = 1 };

[[nodiscard]] constexpr Side oppositeSide(Side side) noexcept {
    return side == Side::Buy ? Side::Ask : Side::Buy;
}

enum class TimeInForce : std::uint8_t {
    GTC,  // Good-til-canceled: rests on book until filled or canceled
    IOC,  // Immediate-or-cancel: fill what's available, cancel the rest
    FOK   // Fill-or-kill: fill entire quantity or reject entirely
};

enum class OrderType : std::uint8_t { Limit, Market };

}  // namespace ledgerline
