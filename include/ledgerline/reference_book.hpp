#pragma once

// Obviously-correct book. std::map of FIFO lists, one map per side.
// Allocates on the hot path on purpose. The differential fuzzer requires this
// and OrderBook to emit the same events and the same price-time state.
// Matching rules are written out again here so a shared helper cannot hide
// the same bug in both books.

#include "ledgerline/config.hpp"
#include "ledgerline/messages.hpp"

#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <utility>
#include <vector>

namespace ledgerline {

class ReferenceBook {
public:
    explicit ReferenceBook(BookConfig config);

    template <typename Sink>
    void add(const NewOrder& order, Sink&& sink);

    template <typename Sink>
    void cancel(const CancelRequest& request, Sink&& sink);

    template <typename Sink>
    void modify(const ModifyRequest& request, Sink&& sink);

    template <typename Sink>
    void replace(const ModifyRequest& request, Sink&& sink);

    [[nodiscard]] Quote bestBid() const noexcept;
    [[nodiscard]] Quote bestAsk() const noexcept;
    [[nodiscard]] Quantity depthAt(Side side, Price price) const noexcept;
    [[nodiscard]] Volume volume() const noexcept;
    [[nodiscard]] std::uint32_t liveOrders() const noexcept { return live_; }
    [[nodiscard]] const BookConfig& config() const noexcept { return config_; }

    template <typename Fn>
    void visit(Fn&& fn) const;

    [[nodiscard]] AuditStatus audit() const noexcept;

private:
    struct ROrder {
        OrderId id = INVALID_ORDER_ID;
        Side side = Side::Buy;
        Price price{};
        Quantity openQty = 0;
        std::uint32_t tick = 0;
    };

    using Level = std::list<ROrder>;
    using Book = std::map<std::uint32_t, Level>;

    struct Loc {
        bool live = false;
        Side side = Side::Buy;
        std::uint32_t tick = 0;
        Level::iterator it{};
    };

    [[nodiscard]] bool liveId(OrderId id) const noexcept;
    void eraseLive(Loc& loc) noexcept;
    void pushResting(OrderId id, Side side, Price price, std::uint32_t tick, Quantity qty);

    [[nodiscard]] Quantity available(Side aggressor, bool limited, Price limit) const;

    template <typename Sink>
    void take(Side aggressor, bool limited, Price limit, OrderId takerId, std::uint64_t sequence,
              Quantity& remaining, Sink&& sink);

    template <typename Sink>
    void reprice(Loc& loc, Price newPrice, std::uint32_t newTick, Quantity newQty,
                 std::uint64_t sequence, Sink&& sink);

    template <typename Sink>
    bool prepareModify(const ModifyRequest& request, Sink&& sink, Loc*& loc, std::uint32_t& tick);

    BookConfig config_{};
    Book bids_{};
    Book asks_{};
    std::vector<Loc> locs_{};
    std::uint32_t live_ = 0;
    Quantity admitted_ = 0;
    Quantity executed_ = 0;
    Quantity pulled_ = 0;
    Quantity resting_ = 0;
};

inline ReferenceBook::ReferenceBook(BookConfig config) : config_(validated(config)) {
    locs_.resize(static_cast<std::size_t>(config.maxOrderId) + 1u);
}

inline bool ReferenceBook::liveId(OrderId id) const noexcept {
    return id != INVALID_ORDER_ID && id <= config_.maxOrderId && locs_[id].live;
}

inline void ReferenceBook::eraseLive(Loc& loc) noexcept {
    Book& book = loc.side == Side::Buy ? bids_ : asks_;
    resting_ -= loc.it->openQty;
    Level& level = book.find(loc.tick)->second;
    level.erase(loc.it);
    if (level.empty()) {
        book.erase(loc.tick);
    }
    loc.live = false;
    --live_;
}

inline void ReferenceBook::pushResting(OrderId id, Side side, Price price, std::uint32_t tick,
                                       Quantity qty) {
    Book& book = side == Side::Buy ? bids_ : asks_;
    Level& level = book[tick];
    level.push_back(ROrder{id, side, price, qty, tick});
    Loc& loc = locs_[id];
    loc.live = true;
    loc.side = side;
    loc.tick = tick;
    loc.it = std::prev(level.end());
    resting_ += qty;
    ++live_;
}

inline Quantity ReferenceBook::available(Side aggressor, bool limited, Price limit) const {
    Quantity sum = 0;
    auto accumulate = [&](const Level& level, Price price) {
        if (limited) {
            if (aggressor == Side::Buy && price.raw() > limit.raw()) {
                return false;
            }
            if (aggressor == Side::Ask && price.raw() < limit.raw()) {
                return false;
            }
        }
        for (const ROrder& order : level) {
            sum += order.openQty;
        }
        return true;
    };
    if (aggressor == Side::Buy) {
        for (const auto& [tick, level] : asks_) {
            if (!accumulate(level, indexToPrice(config_, tick))) {
                break;
            }
        }
    } else {
        for (auto it = bids_.rbegin(); it != bids_.rend(); ++it) {
            if (!accumulate(it->second, indexToPrice(config_, it->first))) {
                break;
            }
        }
    }
    return sum;
}

template <typename Sink>
void ReferenceBook::take(Side aggressor, bool limited, Price limit, OrderId takerId,
                         std::uint64_t sequence, Quantity& remaining, Sink&& sink) {
    Book& book = aggressor == Side::Buy ? asks_ : bids_;
    while (remaining > 0 && !book.empty()) {
        auto levelIt = aggressor == Side::Buy ? book.begin() : std::prev(book.end());
        const Price price = indexToPrice(config_, levelIt->first);
        if (limited) {
            if (aggressor == Side::Buy && price.raw() > limit.raw()) {
                return;
            }
            if (aggressor == Side::Ask && price.raw() < limit.raw()) {
                return;
            }
        }
        Level& level = levelIt->second;
        ROrder& maker = level.front();
        const Quantity fill = remaining < maker.openQty ? remaining : maker.openQty;
        remaining -= fill;
        maker.openQty -= fill;
        resting_ -= fill;
        executed_ += fill;
        const OrderId makerId = maker.id;
        sink.on(Event::trade(sequence, aggressor, price, fill, makerId, takerId));
        if (maker.openQty == 0) {
            locs_[makerId].live = false;
            --live_;
            level.pop_front();
            if (level.empty()) {
                book.erase(levelIt);
            }
        }
    }
}

template <typename Sink>
void ReferenceBook::reprice(Loc& loc, Price newPrice, std::uint32_t newTick, Quantity newQty,
                            std::uint64_t sequence, Sink&& sink) {
    const Side side = loc.side;
    const OrderId id = loc.it->id;
    pulled_ += loc.it->openQty;
    eraseLive(loc);
    admitted_ += newQty;
    Quantity remaining = newQty;
    take(side, true, newPrice, id, sequence, remaining, sink);
    if (remaining > 0) {
        pushResting(id, side, newPrice, newTick, remaining);
    }
    sink.on(Event::modify(sequence, side, id, newPrice, newQty));
}

template <typename Sink>
bool ReferenceBook::prepareModify(const ModifyRequest& request, Sink&& sink, Loc*& loc,
                                  std::uint32_t& tick) {
    if (!liveId(request.id)) {
        sink.on(Event::reject(request.sequence, request.id, RejectReason::UnknownOrder));
        return false;
    }
    if (request.quantity == 0) {
        sink.on(Event::reject(request.sequence, request.id, RejectReason::InvalidQuantity));
        return false;
    }
    if (!priceToIndex(config_, request.price, tick)) {
        sink.on(Event::reject(request.sequence, request.id, RejectReason::OutOfRange));
        return false;
    }
    loc = &locs_[request.id];
    return true;
}

template <typename Sink>
void ReferenceBook::add(const NewOrder& order, Sink&& sink) {
    static_assert(noexcept(std::declval<Sink&>().on(std::declval<const Event&>())),
                  "event sink must not throw");
    if (order.quantity == 0) {
        sink.on(Event::reject(order.sequence, order.id, RejectReason::InvalidQuantity));
        return;
    }
    if (order.id == INVALID_ORDER_ID || order.id > config_.maxOrderId) {
        sink.on(Event::reject(order.sequence, order.id, RejectReason::InvalidOrder));
        return;
    }
    const bool market = order.type == OrderType::Market;
    std::uint32_t tick = 0;
    if (!market && !priceToIndex(config_, order.price, tick)) {
        sink.on(Event::reject(order.sequence, order.id, RejectReason::OutOfRange));
        return;
    }
    if (liveId(order.id)) {
        sink.on(Event::reject(order.sequence, order.id, RejectReason::DuplicateId));
        return;
    }
    const bool rests = !market && order.tif == TimeInForce::GTC;
    if (rests && live_ >= config_.maxOrders) {
        sink.on(Event::reject(order.sequence, order.id, RejectReason::BookFull));
        return;
    }
    if (order.tif == TimeInForce::FOK &&
        available(order.side, !market, order.price) < order.quantity) {
        sink.on(Event::reject(order.sequence, order.id, RejectReason::FokUnfilled));
        return;
    }

    admitted_ += order.quantity;
    const Price ackPrice = market ? Price::zero() : order.price;
    sink.on(Event::ack(order.sequence, order.side, order.id, ackPrice, order.quantity));

    Quantity remaining = order.quantity;
    take(order.side, !market, order.price, order.id, order.sequence, remaining, sink);
    if (remaining == 0) {
        return;
    }
    if (rests) {
        pushResting(order.id, order.side, order.price, tick, remaining);
        return;
    }
    pulled_ += remaining;
    sink.on(Event::cancel(order.sequence, order.side, order.id, ackPrice, remaining));
}

template <typename Sink>
void ReferenceBook::cancel(const CancelRequest& request, Sink&& sink) {
    static_assert(noexcept(std::declval<Sink&>().on(std::declval<const Event&>())),
                  "event sink must not throw");
    if (!liveId(request.id)) {
        sink.on(Event::reject(request.sequence, request.id, RejectReason::UnknownOrder));
        return;
    }
    Loc& loc = locs_[request.id];
    const Side side = loc.side;
    const Price price = loc.it->price;
    const Quantity quantity = loc.it->openQty;
    pulled_ += quantity;
    eraseLive(loc);
    sink.on(Event::cancel(request.sequence, side, request.id, price, quantity));
}

template <typename Sink>
void ReferenceBook::modify(const ModifyRequest& request, Sink&& sink) {
    static_assert(noexcept(std::declval<Sink&>().on(std::declval<const Event&>())),
                  "event sink must not throw");
    Loc* loc = nullptr;
    std::uint32_t tick = 0;
    if (!prepareModify(request, sink, loc, tick)) {
        return;
    }
    ROrder& order = *loc->it;
    if (request.price == order.price && request.quantity < order.openQty) {
        const Quantity delta = order.openQty - request.quantity;
        order.openQty = request.quantity;
        resting_ -= delta;
        pulled_ += delta;
        sink.on(
            Event::modify(request.sequence, order.side, order.id, order.price, request.quantity));
        return;
    }
    if (request.price == order.price && request.quantity == order.openQty) {
        sink.on(
            Event::modify(request.sequence, order.side, order.id, order.price, request.quantity));
        return;
    }
    reprice(*loc, request.price, tick, request.quantity, request.sequence, sink);
}

template <typename Sink>
void ReferenceBook::replace(const ModifyRequest& request, Sink&& sink) {
    static_assert(noexcept(std::declval<Sink&>().on(std::declval<const Event&>())),
                  "event sink must not throw");
    Loc* loc = nullptr;
    std::uint32_t tick = 0;
    if (!prepareModify(request, sink, loc, tick)) {
        return;
    }
    reprice(*loc, request.price, tick, request.quantity, request.sequence, sink);
}

inline Quote ReferenceBook::bestBid() const noexcept {
    if (bids_.empty()) {
        return {};
    }
    return Quote{true, indexToPrice(config_, bids_.rbegin()->first)};
}

inline Quote ReferenceBook::bestAsk() const noexcept {
    if (asks_.empty()) {
        return {};
    }
    return Quote{true, indexToPrice(config_, asks_.begin()->first)};
}

inline Quantity ReferenceBook::depthAt(Side side, Price price) const noexcept {
    std::uint32_t tick = 0;
    if (!priceToIndex(config_, price, tick)) {
        return 0;
    }
    const Book& book = side == Side::Buy ? bids_ : asks_;
    const auto it = book.find(tick);
    if (it == book.end()) {
        return 0;
    }
    Quantity total = 0;
    for (const ROrder& order : it->second) {
        total += order.openQty;
    }
    return total;
}

inline Volume ReferenceBook::volume() const noexcept {
    return Volume{admitted_, executed_, pulled_, resting_};
}

template <typename Fn>
void ReferenceBook::visit(Fn&& fn) const {
    for (auto it = bids_.rbegin(); it != bids_.rend(); ++it) {
        for (const ROrder& order : it->second) {
            fn(Side::Buy, order.price, order.id, order.openQty);
        }
    }
    for (const auto& [tick, level] : asks_) {
        (void)tick;
        for (const ROrder& order : level) {
            fn(Side::Ask, order.price, order.id, order.openQty);
        }
    }
}

inline AuditStatus ReferenceBook::audit() const noexcept {
    if (!volume().conserved()) {
        return AuditStatus::Conservation;
    }
    if (!bids_.empty() && !asks_.empty() && bids_.rbegin()->first >= asks_.begin()->first) {
        return AuditStatus::Crossed;
    }
    std::uint32_t seen = 0;
    Quantity resting = 0;
    auto walk = [&](const Book& book, Side side) -> AuditStatus {
        for (const auto& [tick, level] : book) {
            if (level.empty()) {
                return AuditStatus::LevelTotal;
            }
            for (const ROrder& order : level) {
                if (!liveId(order.id) || order.side != side || order.tick != tick ||
                    order.openQty == 0 || locs_[order.id].tick != tick) {
                    return AuditStatus::IdMap;
                }
                ++seen;
                resting += order.openQty;
            }
        }
        return AuditStatus::Ok;
    };
    if (const AuditStatus status = walk(bids_, Side::Buy); status != AuditStatus::Ok) {
        return status;
    }
    if (const AuditStatus status = walk(asks_, Side::Ask); status != AuditStatus::Ok) {
        return status;
    }
    if (seen != live_ || resting != resting_) {
        return AuditStatus::Conservation;
    }
    return AuditStatus::Ok;
}

}  // namespace ledgerline
