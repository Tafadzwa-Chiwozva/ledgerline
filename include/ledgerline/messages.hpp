#pragma once

#include "ledgerline/price.hpp"
#include "ledgerline/types.hpp"

#include <cstdint>

namespace ledgerline {

struct NewOrder {
    std::uint64_t sequence = 0;
    OrderId id = INVALID_ORDER_ID;
    Side side = Side::Buy;
    Price price{};
    Quantity quantity = 0;
    OrderType type = OrderType::Limit;
    TimeInForce tif = TimeInForce::GTC;
};

struct CancelRequest {
    std::uint64_t sequence = 0;
    OrderId id = INVALID_ORDER_ID;
};

struct ModifyRequest {
    std::uint64_t sequence = 0;
    OrderId id = INVALID_ORDER_ID;
    Price price{};
    Quantity quantity = 0;
};

enum class EventKind : std::uint8_t { Ack = 0, Trade = 1, Cancel = 2, Modify = 3, Reject = 4 };

enum class RejectReason : std::uint8_t {
    None = 0,
    DuplicateId = 1,
    UnknownOrder = 2,
    InvalidQuantity = 3,
    InvalidPrice = 4,
    OutOfRange = 5,
    BookFull = 6,
    FokUnfilled = 7,
    InvalidOrder = 8
};

// A single outbound report. Trades use makerId/takerId; other kinds use orderId.
// `quantity` is the admitted size on Ack, the fill size on Trade, the pulled
// size on Cancel, and the requested new size on Modify (not the post-fill
// remainder). Sequence is the originating command's sequence, which for a
// trade is the aggressor's.
struct Event {
    EventKind kind = EventKind::Reject;
    RejectReason reason = RejectReason::None;
    Side side = Side::Buy;
    OrderId orderId = INVALID_ORDER_ID;
    OrderId makerId = INVALID_ORDER_ID;
    OrderId takerId = INVALID_ORDER_ID;
    Price price{};
    Quantity quantity = 0;
    std::uint64_t sequence = 0;

    friend bool operator==(const Event&, const Event&) = default;

    static Event ack(std::uint64_t sequence, Side side, OrderId id, Price price,
                     Quantity quantity) {
        Event event{};
        event.kind = EventKind::Ack;
        event.side = side;
        event.orderId = id;
        event.price = price;
        event.quantity = quantity;
        event.sequence = sequence;
        return event;
    }

    static Event trade(std::uint64_t sequence, Side takerSide, Price price, Quantity quantity,
                       OrderId makerId, OrderId takerId) {
        Event event{};
        event.kind = EventKind::Trade;
        event.side = takerSide;
        event.orderId = takerId;
        event.makerId = makerId;
        event.takerId = takerId;
        event.price = price;
        event.quantity = quantity;
        event.sequence = sequence;
        return event;
    }

    static Event cancel(std::uint64_t sequence, Side side, OrderId id, Price price,
                        Quantity quantity) {
        Event event{};
        event.kind = EventKind::Cancel;
        event.side = side;
        event.orderId = id;
        event.price = price;
        event.quantity = quantity;
        event.sequence = sequence;
        return event;
    }

    static Event modify(std::uint64_t sequence, Side side, OrderId id, Price price,
                        Quantity quantity) {
        Event event{};
        event.kind = EventKind::Modify;
        event.side = side;
        event.orderId = id;
        event.price = price;
        event.quantity = quantity;
        event.sequence = sequence;
        return event;
    }

    static Event reject(std::uint64_t sequence, OrderId id, RejectReason reason) {
        Event event{};
        event.kind = EventKind::Reject;
        event.reason = reason;
        event.orderId = id;
        event.sequence = sequence;
        return event;
    }
};

// After every public call:
//   admitted == 2 * executed + pulled + resting.
// `executed` is trade quantity counted once. Each trade retires one admitted
// unit on the maker and one on the taker, so it appears twice on the left
// and once in `executed`. A replace counts as a pull of the old open size
// plus an admit of the new size.
struct Volume {
    Quantity admitted = 0;
    Quantity executed = 0;
    Quantity pulled = 0;
    Quantity resting = 0;

    [[nodiscard]] bool conserved() const noexcept {
        return admitted == executed + executed + pulled + resting;
    }

    friend bool operator==(const Volume&, const Volume&) = default;
};

enum class AuditStatus : std::uint8_t {
    Ok = 0,
    Crossed,
    BestPrice,
    LevelTotal,
    Link,
    IdMap,
    Conservation,
    Occupancy
};

}  // namespace ledgerline
