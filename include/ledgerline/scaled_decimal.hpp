#pragma once

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace ledgerline {

// Fixed-point with 8 decimal places. Coinbase sends prices and sizes as
// decimal strings. A double would make two equal levels compare unequal.
inline constexpr std::int64_t kDecimalScale = 100'000'000;

[[nodiscard]] inline bool parseScaled(std::string_view text, std::int64_t& out) noexcept {
    if (text.empty() || text.size() > 40) {
        return false;
    }
    std::size_t i = 0;
    bool neg = false;
    if (text[i] == '+') {
        ++i;
    } else if (text[i] == '-') {
        neg = true;
        ++i;
    }
    if (i >= text.size()) {
        return false;
    }
    std::int64_t whole = 0;
    bool sawDigit = false;
    for (; i < text.size() && text[i] != '.'; ++i) {
        const char c = text[i];
        if (c < '0' || c > '9') {
            return false;
        }
        sawDigit = true;
        const int digit = c - '0';
        if (whole > (std::numeric_limits<std::int64_t>::max() - digit) / 10) {
            return false;
        }
        whole = whole * 10 + digit;
    }
    std::int64_t frac = 0;
    int places = 0;
    if (i < text.size() && text[i] == '.') {
        ++i;
        for (; i < text.size(); ++i) {
            const char c = text[i];
            if (c < '0' || c > '9') {
                return false;
            }
            sawDigit = true;
            if (places >= 8) {
                if (c != '0') {
                    return false;
                }
                continue;
            }
            frac = frac * 10 + (c - '0');
            ++places;
        }
    }
    if (!sawDigit || i != text.size()) {
        return false;
    }
    while (places < 8) {
        frac *= 10;
        ++places;
    }
    if (whole > (std::numeric_limits<std::int64_t>::max() - frac) / kDecimalScale) {
        return false;
    }
    const std::int64_t magnitude = whole * kDecimalScale + frac;
    if (neg && magnitude < 0) {
        return false;
    }
    out = neg ? -magnitude : magnitude;
    return true;
}

[[nodiscard]] inline std::string formatScaled(std::int64_t value) {
    const bool neg = value < 0;
    std::uint64_t mag = 0;
    if (neg) {
        mag = static_cast<std::uint64_t>(-(value + 1)) + 1u;
    } else {
        mag = static_cast<std::uint64_t>(value);
    }
    const std::uint64_t scale = static_cast<std::uint64_t>(kDecimalScale);
    const std::uint64_t whole = mag / scale;
    std::uint64_t frac = mag % scale;
    std::string out = neg ? "-" : "";
    out += std::to_string(whole);
    if (frac == 0) {
        return out;
    }
    out.push_back('.');
    char digits[8];
    for (int i = 7; i >= 0; --i) {
        digits[i] = static_cast<char>('0' + static_cast<int>(frac % 10u));
        frac /= 10u;
    }
    int last = 7;
    while (last >= 0 && digits[last] == '0') {
        --last;
    }
    out.append(digits, static_cast<std::size_t>(last + 1));
    return out;
}

}  // namespace ledgerline
