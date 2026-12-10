#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ledgerline {

// Single-producer single-consumer queue. Capacity is a power of two.
//
// write_ is owned by the producer and read_ by the consumer. Each sits on its
// own cache line, so a store of one does not bounce the line the other side
// is spinning on.
//
// tryPush writes the slot, then release-stores write_. tryPop acquire-loads
// write_ before it reads the slot. That pair is the happens-before edge: the
// slot writes are visible to the consumer without seq_cst.
//
// The other edge is the empty/full test. tryPop release-stores read_ after it
// has finished with the slot. tryPush acquire-loads read_ before it reuses
// that slot. If that load were relaxed, the producer could observe a stale
// full ring and drop, or overwrite a slot the consumer is still reading.
//
// Both indexes are std::atomic. A relaxed load of the other side's index
// would be a data race if that index were a plain integer. "It works on x86"
// is not the argument used here.
template <typename T, std::size_t Capacity>
class SpscRing {
public:
    static_assert(std::is_trivially_copyable_v<T>, "SpscRing slots are copied as bytes");
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "SpscRing capacity must be a power of two");

    SpscRing() = default;
    SpscRing(const SpscRing&) = delete;
    SpscRing& operator=(const SpscRing&) = delete;

    [[nodiscard]] bool tryPush(const T& item) noexcept {
        const std::uint64_t w = write_.load(std::memory_order_relaxed);
        const std::uint64_t r = read_.load(std::memory_order_acquire);
        if (w - r == Capacity) {
            return false;
        }
        slots_[w & kMask] = item;
        write_.store(w + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool tryPop(T& out) noexcept {
        const std::uint64_t r = read_.load(std::memory_order_relaxed);
        const std::uint64_t w = write_.load(std::memory_order_acquire);
        if (r == w) {
            return false;
        }
        out = slots_[r & kMask];
        read_.store(r + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept { return Capacity; }

private:
    static constexpr std::uint64_t kMask = Capacity - 1;

    alignas(64) std::atomic<std::uint64_t> write_{0};
    alignas(64) std::atomic<std::uint64_t> read_{0};
    alignas(64) T slots_[Capacity]{};
};

}  // namespace ledgerline
