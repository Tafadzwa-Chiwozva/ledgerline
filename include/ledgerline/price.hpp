#pragma once

#include <compare>
#include <cstdint>
#include <limits>
#include <string>

namespace ledgerline {

class Price {
public:
    using RawType = std::int64_t;
    static constexpr int DECIMAL_PLACES = 8;
    static constexpr RawType MULTIPLIER = 100'000'000;  // 10^8

    constexpr Price() noexcept = default;

    static constexpr Price fromRaw(RawType raw) noexcept {
        Price p;
        p.raw_ = raw;
        return p;
    }

    static constexpr Price fromDouble(double value) noexcept {
        return fromRaw(static_cast<RawType>(value * static_cast<double>(MULTIPLIER)));
    }

    static constexpr Price fromInt(RawType integerPart, RawType fractionalPart = 0) noexcept {
        return fromRaw(integerPart * MULTIPLIER + fractionalPart);
    }

    [[nodiscard]] constexpr RawType raw() const noexcept { return raw_; }

    [[nodiscard]] constexpr double toDouble() const noexcept {
        return static_cast<double>(raw_) / static_cast<double>(MULTIPLIER);
    }

    [[nodiscard]] constexpr RawType integerPart() const noexcept { return raw_ / MULTIPLIER; }

    [[nodiscard]] constexpr RawType fractionalPart() const noexcept { return raw_ % MULTIPLIER; }

    [[nodiscard]] std::string toString() const {
        auto intPart = integerPart();
        auto fracPart = fractionalPart();
        if (fracPart < 0)
            fracPart = -fracPart;

        std::string fracStr = std::to_string(fracPart);
        while (fracStr.length() < DECIMAL_PLACES) {
            fracStr = "0" + fracStr;
        }
        while (fracStr.length() > 1 && fracStr.back() == '0') {
            fracStr.pop_back();
        }

        return std::to_string(intPart) + "." + fracStr;
    }

    constexpr auto operator<=>(const Price& other) const noexcept = default;
    constexpr bool operator==(const Price& other) const noexcept = default;

    constexpr Price operator+(Price other) const noexcept { return fromRaw(raw_ + other.raw_); }
    constexpr Price operator-(Price other) const noexcept { return fromRaw(raw_ - other.raw_); }
    constexpr Price& operator+=(Price other) noexcept {
        raw_ += other.raw_;
        return *this;
    }
    constexpr Price& operator-=(Price other) noexcept {
        raw_ -= other.raw_;
        return *this;
    }

    static constexpr Price zero() noexcept { return fromRaw(0); }

    static constexpr Price max() noexcept { return fromRaw(std::numeric_limits<RawType>::max()); }

    static constexpr Price min() noexcept { return fromRaw(std::numeric_limits<RawType>::min()); }

    static constexpr Price tick() noexcept { return fromRaw(1); }

    [[nodiscard]] constexpr bool isValid() const noexcept { return raw_ > 0; }

private:
    RawType raw_ = 0;
};

static_assert(sizeof(Price) == sizeof(Price::RawType), "Price should be as small as its raw type");
static_assert(std::is_trivially_copyable_v<Price>, "Price must be trivially copyable");

}  // namespace ledgerline
