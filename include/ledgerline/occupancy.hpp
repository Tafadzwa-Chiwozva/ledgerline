#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace ledgerline {

// Hierarchical bitset over the tick window. Finding the next occupied price
// after a level empties is a handful of word operations, including across a
// gap, instead of a scan of the price array. Four layers cover up to 2^24
// ticks; the top layer is tiny and is scanned directly.
class Occupancy {
public:
    static constexpr std::uint32_t npos = 0xffffffffu;

    explicit Occupancy(std::uint32_t ticks) : ticks_(ticks) {
        std::uint32_t bits = ticks == 0 ? 1u : ticks;
        for (int level = 0; level < kLayers; ++level) {
            layers_[level].bits = bits;
            const std::uint32_t words = (bits + 63u) / 64u;
            layers_[level].words = words;
            layers_[level].data = std::make_unique<std::uint64_t[]>(words);
            if (level + 1 == kLayers || words <= 1u) {
                top_ = level;
                break;
            }
            bits = words;
        }
    }

    Occupancy(const Occupancy&) = delete;
    Occupancy& operator=(const Occupancy&) = delete;
    Occupancy(Occupancy&&) noexcept = default;
    Occupancy& operator=(Occupancy&&) noexcept = default;

    void set(std::uint32_t index) noexcept { setAt(0, index); }

    void clear(std::uint32_t index) noexcept { clearAt(0, index); }

    [[nodiscard]] bool test(std::uint32_t index) const noexcept {
        if (index >= ticks_) {
            return false;
        }
        const auto& layer = layers_[0];
        return (layer.data[index >> 6] & (std::uint64_t{1} << (index & 63u))) != 0;
    }

    [[nodiscard]] std::uint32_t highest() const noexcept {
        if (ticks_ == 0) {
            return npos;
        }
        return highestAtOrBelow(0, ticks_ - 1);
    }

    [[nodiscard]] std::uint32_t lowest() const noexcept { return lowestAtOrAbove(0, 0); }

    // Greatest occupied tick strictly below `index`, or npos.
    [[nodiscard]] std::uint32_t prev(std::uint32_t index) const noexcept {
        if (index == 0 || index == npos) {
            return npos;
        }
        if (index > ticks_) {
            index = ticks_;
        }
        return highestAtOrBelow(0, index - 1);
    }

    // Least occupied tick strictly above `index`, or npos.
    [[nodiscard]] std::uint32_t next(std::uint32_t index) const noexcept {
        if (ticks_ == 0 || index >= ticks_ - 1) {
            return npos;
        }
        return lowestAtOrAbove(0, index + 1);
    }

    [[nodiscard]] std::uint32_t ticks() const noexcept { return ticks_; }

private:
    static constexpr int kLayers = 6;

    struct Layer {
        std::unique_ptr<std::uint64_t[]> data{};
        std::uint32_t bits = 0;
        std::uint32_t words = 0;
    };

    void setAt(int level, std::uint32_t index) noexcept {
        Layer& layer = layers_[level];
        const std::uint32_t word = index >> 6;
        const std::uint64_t mask = std::uint64_t{1} << (index & 63u);
        if ((layer.data[word] & mask) != 0) {
            return;
        }
        const bool wasZero = layer.data[word] == 0;
        layer.data[word] |= mask;
        if (wasZero && level < top_) {
            setAt(level + 1, word);
        }
    }

    void clearAt(int level, std::uint32_t index) noexcept {
        Layer& layer = layers_[level];
        const std::uint32_t word = index >> 6;
        const std::uint64_t mask = std::uint64_t{1} << (index & 63u);
        if ((layer.data[word] & mask) == 0) {
            return;
        }
        layer.data[word] &= ~mask;
        if (layer.data[word] == 0 && level < top_) {
            clearAt(level + 1, word);
        }
    }

    [[nodiscard]] std::uint32_t highestAtOrBelow(int level, std::uint32_t index) const noexcept {
        const Layer& layer = layers_[level];
        if (layer.bits == 0) {
            return npos;
        }
        if (index >= layer.bits) {
            index = layer.bits - 1;
        }
        const std::uint32_t word = index >> 6;
        const std::uint32_t bit = index & 63u;
        const std::uint64_t mask =
            bit == 63u ? ~std::uint64_t{0} : ((std::uint64_t{1} << (bit + 1u)) - 1u);
        const std::uint64_t masked = layer.data[word] & mask;
        if (masked != 0) {
            return (word << 6) + static_cast<std::uint32_t>(63 - std::countl_zero(masked));
        }
        if (word == 0) {
            return npos;
        }
        if (level >= top_) {
            for (std::uint32_t w = word - 1;; --w) {
                if (layer.data[w] != 0) {
                    return (w << 6) +
                           static_cast<std::uint32_t>(63 - std::countl_zero(layer.data[w]));
                }
                if (w == 0) {
                    break;
                }
            }
            return npos;
        }
        const std::uint32_t prevWord = highestAtOrBelow(level + 1, word - 1);
        if (prevWord == npos) {
            return npos;
        }
        return (prevWord << 6) +
               static_cast<std::uint32_t>(63 - std::countl_zero(layer.data[prevWord]));
    }

    [[nodiscard]] std::uint32_t lowestAtOrAbove(int level, std::uint32_t index) const noexcept {
        const Layer& layer = layers_[level];
        if (index >= layer.bits) {
            return npos;
        }
        const std::uint32_t word = index >> 6;
        const std::uint32_t bit = index & 63u;
        const std::uint64_t mask = ~((std::uint64_t{1} << bit) - 1u);
        const std::uint64_t masked = layer.data[word] & mask;
        if (masked != 0) {
            const std::uint32_t found =
                (word << 6) + static_cast<std::uint32_t>(std::countr_zero(masked));
            return found < layer.bits ? found : npos;
        }
        if (level >= top_) {
            for (std::uint32_t w = word + 1; w < layer.words; ++w) {
                if (layer.data[w] != 0) {
                    const std::uint32_t found =
                        (w << 6) + static_cast<std::uint32_t>(std::countr_zero(layer.data[w]));
                    return found < layer.bits ? found : npos;
                }
            }
            return npos;
        }
        const std::uint32_t nextWord = lowestAtOrAbove(level + 1, word + 1);
        if (nextWord == npos || nextWord >= layer.words) {
            return npos;
        }
        const std::uint32_t found =
            (nextWord << 6) + static_cast<std::uint32_t>(std::countr_zero(layer.data[nextWord]));
        return found < layer.bits ? found : npos;
    }

    std::uint32_t ticks_ = 0;
    int top_ = 0;
    Layer layers_[kLayers]{};
};

}  // namespace ledgerline
