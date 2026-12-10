#pragma once

#include "ledgerline/sha256.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>

namespace ledgerline {

// Aggregated price-level book for a market-data feed. This is not OrderBook.
// Level 2 has no order id and no time priority, and a BTC-USD snapshot spans
// far more ticks than a dense index can keep hot. Empty ticks would dominate
// a 4-byte index from a penny to six figures. The feed is also hundreds of
// messages per second, not the matching engine's millions, so a pair of
// ordered maps is the structure that matches the data. Best bid is the first
// key of the descending map. Best ask is the first key of the ascending map.
class L2Book {
public:
    struct Level {
        std::int64_t price = 0;
        std::int64_t qty = 0;
    };

    void clear() noexcept {
        bids_.clear();
        asks_.clear();
    }

    void setLevel(bool bid, std::int64_t price, std::int64_t qty) {
        if (bid) {
            if (qty <= 0) {
                bids_.erase(price);
            } else {
                bids_[price] = qty;
            }
            return;
        }
        if (qty <= 0) {
            asks_.erase(price);
        } else {
            asks_[price] = qty;
        }
    }

    [[nodiscard]] std::int64_t qtyAt(bool bid, std::int64_t price) const {
        if (bid) {
            const auto it = bids_.find(price);
            return it == bids_.end() ? 0 : it->second;
        }
        const auto it = asks_.find(price);
        return it == asks_.end() ? 0 : it->second;
    }

    [[nodiscard]] std::optional<Level> bestBid() const {
        if (bids_.empty()) {
            return std::nullopt;
        }
        return Level{bids_.begin()->first, bids_.begin()->second};
    }

    [[nodiscard]] std::optional<Level> bestAsk() const {
        if (asks_.empty()) {
            return std::nullopt;
        }
        return Level{asks_.begin()->first, asks_.begin()->second};
    }

    // A locked book (bid == ask) is treated as crossed. The feed should not
    // publish one, and a consumer must not keep trading on it.
    [[nodiscard]] bool crossed() const {
        if (bids_.empty() || asks_.empty()) {
            return false;
        }
        return bids_.begin()->first >= asks_.begin()->first;
    }

    [[nodiscard]] std::size_t bidLevels() const noexcept { return bids_.size(); }
    [[nodiscard]] std::size_t askLevels() const noexcept { return asks_.size(); }

    template <typename Fn>
    void forEachBid(Fn&& fn) const {
        for (const auto& [price, qty] : bids_) {
            fn(price, qty);
        }
    }

    template <typename Fn>
    void forEachAsk(Fn&& fn) const {
        for (const auto& [price, qty] : asks_) {
            fn(price, qty);
        }
    }

private:
    std::map<std::int64_t, std::int64_t, std::greater<>> bids_;
    std::map<std::int64_t, std::int64_t> asks_;
};

inline void hashBook(const L2Book& book, Sha256& sha) {
    auto line = [&](char side, std::int64_t price, std::int64_t qty) {
        sha.update(std::string_view(&side, 1));
        sha.update(" ");
        const std::string p = std::to_string(price);
        const std::string q = std::to_string(qty);
        sha.update(p);
        sha.update(" ");
        sha.update(q);
        sha.update("\n");
    };
    book.forEachBid([&](std::int64_t price, std::int64_t qty) { line('B', price, qty); });
    book.forEachAsk([&](std::int64_t price, std::int64_t qty) { line('A', price, qty); });
}

[[nodiscard]] inline std::string bookDigestHex(const L2Book& book) {
    Sha256 sha;
    hashBook(book, sha);
    const auto dig = sha.digest();
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (std::size_t i = 0; i < dig.size(); ++i) {
        out[i * 2] = kHex[dig[i] >> 4];
        out[i * 2 + 1] = kHex[dig[i] & 0x0f];
    }
    return out;
}

}  // namespace ledgerline
