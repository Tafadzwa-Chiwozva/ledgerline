#pragma once

// HdrHistogram-style recorder for integer nanoseconds.
//
// Below 256 ns each bucket is one nanosecond. From 256 ns up, each power-of-two
// magnitude is split into 128 buckets, so the bucket width is value/128 and the
// recorded percentile is the inclusive top of its bucket (it never understates
// the sample). The absolute maximum is stored exactly and returned for p100.

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ledgerline {

class HdrHistogram {
public:
    static constexpr int kSubBits = 7;
    static constexpr int kSub = 1 << kSubBits;  // 128
    static constexpr int kExact = kSub * 2;     // 256 one-nanosecond buckets
    static constexpr int kMaxMag = 62;
    static constexpr int kBuckets = kMaxMag * kSub + kSub;

    HdrHistogram() : counts_(static_cast<std::size_t>(kBuckets), 0) {}

    void record(std::uint64_t value) noexcept {
        const int index = bucket(value);
        ++counts_[static_cast<std::size_t>(index)];
        ++total_;
        if (value > max_) {
            max_ = value;
        }
    }

    [[nodiscard]] std::uint64_t samples() const noexcept { return total_; }
    [[nodiscard]] std::uint64_t maximum() const noexcept { return max_; }

    // Calls fn(upper_bound_ns, cumulative_count) for each occupied bucket.
    template <typename Fn>
    void forEach(Fn&& fn) const {
        std::uint64_t cumulative = 0;
        for (int i = 0; i < kBuckets; ++i) {
            const std::uint64_t count = counts_[static_cast<std::size_t>(i)];
            if (count == 0) {
                continue;
            }
            cumulative += count;
            fn(upper(i), cumulative);
        }
    }

    // q is in [0, 1]. q == 1 returns the exact maximum. Otherwise the result is
    // the smallest bucket upper bound whose cumulative count reaches ceil(q * n).
    [[nodiscard]] std::uint64_t valueAt(double q) const noexcept {
        if (total_ == 0) {
            return 0;
        }
        if (q >= 1.0) {
            return max_;
        }
        if (q <= 0.0) {
            q = 0.0;
        }
        const double needReal = std::ceil(q * static_cast<double>(total_));
        std::uint64_t need = needReal <= 1.0 ? 1 : static_cast<std::uint64_t>(needReal);
        if (need > total_) {
            need = total_;
        }
        std::uint64_t cumulative = 0;
        for (int i = 0; i < kBuckets; ++i) {
            cumulative += counts_[static_cast<std::size_t>(i)];
            if (cumulative >= need) {
                return upper(i);
            }
        }
        return max_;
    }

    [[nodiscard]] static int bucket(std::uint64_t value) noexcept {
        if (value < static_cast<std::uint64_t>(kExact)) {
            return static_cast<int>(value);
        }
        const int mag = 63 - __builtin_clzll(value);
        const int shift = mag - kSubBits;
        const int sub = static_cast<int>((value >> shift) & static_cast<std::uint64_t>(kSub - 1));
        return mag * kSub + sub;
    }

    [[nodiscard]] static std::uint64_t lower(int index) noexcept {
        if (index < kExact) {
            return static_cast<std::uint64_t>(index);
        }
        const int mag = index / kSub;
        const int sub = index % kSub;
        const int shift = mag - kSubBits;
        return (static_cast<std::uint64_t>(kSub) + static_cast<std::uint64_t>(sub)) << shift;
    }

    [[nodiscard]] static std::uint64_t upper(int index) noexcept {
        if (index < kExact) {
            return static_cast<std::uint64_t>(index);
        }
        const int mag = index / kSub;
        const int shift = mag - kSubBits;
        return lower(index) + (std::uint64_t{1} << shift) - 1u;
    }

private:
    std::vector<std::uint64_t> counts_;
    std::uint64_t total_ = 0;
    std::uint64_t max_ = 0;
};

}  // namespace ledgerline
