#pragma once

#include "ledgerline/config.hpp"

#include <cstdint>
#include <memory>

namespace ledgerline {

// One command to the single-writer engine. The gRPC threads are not the
// producer. One ingress thread copies these into the SPSC ring.
struct GatewayCommand {
    enum class Op : std::uint8_t { Submit = 0, Cancel = 1, Modify = 2, Snapshot = 3 };
    Op op = Op::Submit;
    std::uint8_t side = 0;
    std::uint8_t tif = 0;
    std::uint8_t market = 0;
    std::uint64_t correlation = 0;
    std::uint64_t orderId = 0;
    std::int64_t price = 0;
    std::uint64_t quantity = 0;
};

struct GatewayEvent {
    std::uint8_t kind = 0;
    std::uint8_t reason = 0;
    std::uint8_t side = 0;
    std::uint64_t orderId = 0;
    std::uint64_t makerId = 0;
    std::uint64_t takerId = 0;
    std::int64_t price = 0;
    std::uint64_t quantity = 0;
    std::uint64_t sequence = 0;
};

inline constexpr int kGatewayMaxEvents = 16;
inline constexpr int kGatewayMaxLevels = 32;

struct GatewayResult {
    std::uint16_t count = 0;
    std::uint8_t truncated = 0;
    std::uint8_t rejected = 0;
    std::uint8_t bidOk = 0;
    std::uint8_t askOk = 0;
    std::int64_t bestBid = 0;
    std::int64_t bestAsk = 0;
    std::uint32_t liveOrders = 0;
    std::uint16_t levelCount = 0;
    std::uint8_t levelsTruncated = 0;
    GatewayEvent events[kGatewayMaxEvents]{};
    struct Level {
        std::uint8_t side = 0;
        std::int64_t price = 0;
        std::uint64_t quantity = 0;
        std::uint64_t orderId = 0;
    } levels[kGatewayMaxLevels]{};
};

struct StreamNote {
    std::uint8_t hasEvent = 0;
    std::uint8_t bidOk = 0;
    std::uint8_t askOk = 0;
    std::uint64_t dropped = 0;
    std::int64_t bestBid = 0;
    std::int64_t bestAsk = 0;
    GatewayEvent event{};
};

// The book is touched by one thread. Callers block until that thread has
// applied the command and published the result.
class Gateway {
public:
    explicit Gateway(BookConfig config);
    ~Gateway();

    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

    void start();
    void stop();

    [[nodiscard]] GatewayResult roundTrip(GatewayCommand command);
    // The report ring is single-consumer. acquireStream fails while another
    // caller holds it. popStream is only valid for that holder.
    [[nodiscard]] bool acquireStream();
    void releaseStream() noexcept;
    [[nodiscard]] bool popStream(StreamNote& out);
    [[nodiscard]] std::uint64_t streamDrops() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ledgerline
