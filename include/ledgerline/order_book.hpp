#pragma once

// Hot-path book. Construction may allocate; add/cancel/modify/replace do not.
//
// Layout:
//   * one uint32 index per tick per side (0 = empty, else level-slot + 1)
//   * a slab of level headers, allocated only for prices that have rested
//   * an order pool addressed by a free list, with a direct id -> order index
//   * a hierarchical occupancy bitset so the next live price is not a scan
//
// A dense PriceLevel[tick] array is the textbook layout and loses on wide
// windows because cold prices still occupy cache lines (see DESIGN.md). The
// index is 4 bytes per tick; the level body is touched only when occupied.

#include "ledgerline/config.hpp"
#include "ledgerline/messages.hpp"
#include "ledgerline/occupancy.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

namespace ledgerline {

// Index sentinel for the order pool. Orders are 32 bytes and linked by slot
// index, not by pointer, so a FIFO walk stays inside one array.
inline constexpr std::uint32_t kNilOrder = 0xffffffffu;

struct alignas(32) Order {
    std::uint32_t prev = kNilOrder;
    std::uint32_t next = kNilOrder;
    std::uint32_t id = 0;
    std::uint32_t tick = 0;
    Quantity openQty = 0;
    std::uint32_t auditMark = 0;
    std::uint8_t side = 0;
    std::uint8_t live = 0;
    std::uint16_t pad = 0;
};

static_assert(sizeof(Order) == 32, "resting order is one cache-line half");
static_assert(alignof(Order) == 32, "orders stay aligned inside the pool");

struct PriceLevel {
    std::uint32_t head = kNilOrder;
    std::uint32_t tail = kNilOrder;
    std::uint32_t count = 0;
    std::uint32_t tick = 0;
    Quantity total = 0;
};

struct Quote {
    bool valid = false;
    Price price{};

    friend bool operator==(const Quote&, const Quote&) = default;
};

class OrderBook {
public:
    explicit OrderBook(BookConfig config);

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;
    OrderBook(OrderBook&&) noexcept = default;
    OrderBook& operator=(OrderBook&&) noexcept = default;
    ~OrderBook() = default;

    template <typename Sink>
    void add(const NewOrder& order, Sink&& sink);

    template <typename Sink>
    void cancel(const CancelRequest& request, Sink&& sink);

    // Price change or size increase loses time priority. A same-price size
    // decrease keeps the queue position. An equal replace is a no-op ack.
    template <typename Sink>
    void modify(const ModifyRequest& request, Sink&& sink);

    // Always cancel-and-reinsert, including a same-price size decrease.
    // This is the flash1 harness contract. Native modify is the exchange rule.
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
    [[nodiscard]] Order* find(OrderId id) const noexcept;
    [[nodiscard]] std::uint32_t slotOf(const Order* order) const noexcept;
    [[nodiscard]] Price priceOf(const Order& order) const noexcept;
    void linkBack(PriceLevel& level, std::uint32_t slot) noexcept;
    void unlink(PriceLevel& level, std::uint32_t slot) noexcept;
    [[nodiscard]] Order* acquire() noexcept;
    void release(Order* order) noexcept;

    [[nodiscard]] PriceLevel* tryLevel(Side side, std::uint32_t tick) noexcept;
    [[nodiscard]] const PriceLevel* tryLevel(Side side, std::uint32_t tick) const noexcept;
    PriceLevel& createLevel(Side side, std::uint32_t tick) noexcept;
    void recycleLevel(Side side, std::uint32_t tick) noexcept;

    void unlinkFull(Order* order) noexcept;
    void rest(Order* order) noexcept;

    [[nodiscard]] Quantity available(Side aggressor, bool limited, Price limit) const noexcept;

    template <typename Sink>
    void take(Side aggressor, bool limited, Price limit, OrderId takerId, std::uint64_t sequence,
              Quantity& remaining, Sink&& sink);

    template <typename Sink>
    void fillMaker(Order* maker, Quantity fill, Side takerSide, OrderId takerId,
                   std::uint64_t sequence, Sink&& sink);

    template <typename Sink>
    void reprice(Order* order, Price newPrice, std::uint32_t newTick, Quantity newQty,
                 std::uint64_t sequence, Sink&& sink);

    template <typename Sink>
    bool prepareModify(const ModifyRequest& request, Sink&& sink, Order*& order,
                       std::uint32_t& tick);

    BookConfig config_{};
    Occupancy bidOcc_;
    Occupancy askOcc_;
    std::unique_ptr<std::uint32_t[]> bidIndex_{};
    std::unique_ptr<std::uint32_t[]> askIndex_{};
    std::unique_ptr<PriceLevel[]> bidLevels_{};
    std::unique_ptr<PriceLevel[]> askLevels_{};
    std::unique_ptr<std::uint32_t[]> bidFree_{};
    std::unique_ptr<std::uint32_t[]> askFree_{};
    std::uint32_t bidFreeTop_ = 0;
    std::uint32_t askFreeTop_ = 0;

    std::unique_ptr<Order[]> orders_{};
    std::unique_ptr<std::uint32_t[]> orderFree_{};
    std::uint32_t orderFreeTop_ = 0;

    // Direct slot table. 0 is empty, otherwise slot + 1. Ids are 1..maxOrderId
    // (at most 16e6), so this is a perfect map: one load, no probe.
    std::unique_ptr<std::uint32_t[]> byId_{};

    std::uint32_t bestBid_ = Occupancy::npos;
    std::uint32_t bestAsk_ = Occupancy::npos;
    std::uint32_t live_ = 0;
    mutable std::uint32_t auditEpoch_ = 0;

    Quantity admitted_ = 0;
    Quantity executed_ = 0;
    Quantity pulled_ = 0;
    Quantity resting_ = 0;
};

inline OrderBook::OrderBook(BookConfig config)
    : config_(validated(config)), bidOcc_(config_.tickCount), askOcc_(config_.tickCount) {
    bidIndex_ = std::make_unique<std::uint32_t[]>(config_.tickCount);
    askIndex_ = std::make_unique<std::uint32_t[]>(config_.tickCount);
    bidLevels_ = std::make_unique<PriceLevel[]>(config_.maxOrders);
    askLevels_ = std::make_unique<PriceLevel[]>(config_.maxOrders);
    bidFree_ = std::make_unique<std::uint32_t[]>(config_.maxOrders);
    askFree_ = std::make_unique<std::uint32_t[]>(config_.maxOrders);
    orders_ = std::make_unique<Order[]>(config_.maxOrders);
    orderFree_ = std::make_unique<std::uint32_t[]>(config_.maxOrders);
    byId_ = std::make_unique<std::uint32_t[]>(static_cast<std::size_t>(config_.maxOrderId) + 1u);
    for (std::uint32_t i = 0; i < config_.maxOrders; ++i) {
        bidFree_[i] = i;
        askFree_[i] = i;
        orderFree_[i] = i;
    }
    bidFreeTop_ = config_.maxOrders;
    askFreeTop_ = config_.maxOrders;
    orderFreeTop_ = config_.maxOrders;
}

inline Order* OrderBook::find(OrderId id) const noexcept {
    if (id == INVALID_ORDER_ID || id > config_.maxOrderId) {
        return nullptr;
    }
    const std::uint32_t slot = byId_[id];
    if (slot == 0) {
        return nullptr;
    }
    return &orders_[slot - 1u];
}

inline std::uint32_t OrderBook::slotOf(const Order* order) const noexcept {
    return static_cast<std::uint32_t>(order - orders_.get());
}

inline Price OrderBook::priceOf(const Order& order) const noexcept {
    return indexToPrice(config_, order.tick);
}

inline void OrderBook::linkBack(PriceLevel& level, std::uint32_t slot) noexcept {
    Order& order = orders_[slot];
    order.prev = level.tail;
    order.next = kNilOrder;
    if (level.tail == kNilOrder) {
        level.head = slot;
    } else {
        orders_[level.tail].next = slot;
    }
    level.tail = slot;
    ++level.count;
}

inline void OrderBook::unlink(PriceLevel& level, std::uint32_t slot) noexcept {
    Order& order = orders_[slot];
    if (order.prev != kNilOrder) {
        orders_[order.prev].next = order.next;
    } else {
        level.head = order.next;
    }
    if (order.next != kNilOrder) {
        orders_[order.next].prev = order.prev;
    } else {
        level.tail = order.prev;
    }
    order.prev = kNilOrder;
    order.next = kNilOrder;
    --level.count;
}

inline Order* OrderBook::acquire() noexcept {
    if (orderFreeTop_ == 0) {
        return nullptr;
    }
    const std::uint32_t index = orderFree_[--orderFreeTop_];
    Order* order = &orders_[index];
    order->prev = kNilOrder;
    order->next = kNilOrder;
    order->live = 0;
    order->auditMark = 0;
    order->openQty = 0;
    return order;
}

inline void OrderBook::release(Order* order) noexcept {
    order->prev = kNilOrder;
    order->next = kNilOrder;
    order->live = 0;
    order->id = 0;
    order->openQty = 0;
    const auto index = static_cast<std::uint32_t>(order - orders_.get());
    orderFree_[orderFreeTop_++] = index;
}

inline PriceLevel* OrderBook::tryLevel(Side side, std::uint32_t tick) noexcept {
    const std::uint32_t slot = side == Side::Buy ? bidIndex_[tick] : askIndex_[tick];
    if (slot == 0) {
        return nullptr;
    }
    return side == Side::Buy ? &bidLevels_[slot - 1u] : &askLevels_[slot - 1u];
}

inline const PriceLevel* OrderBook::tryLevel(Side side, std::uint32_t tick) const noexcept {
    const std::uint32_t slot = side == Side::Buy ? bidIndex_[tick] : askIndex_[tick];
    if (slot == 0) {
        return nullptr;
    }
    return side == Side::Buy ? &bidLevels_[slot - 1u] : &askLevels_[slot - 1u];
}

inline PriceLevel& OrderBook::createLevel(Side side, std::uint32_t tick) noexcept {
    if (PriceLevel* existing = tryLevel(side, tick)) {
        return *existing;
    }
    std::uint32_t& top = side == Side::Buy ? bidFreeTop_ : askFreeTop_;
    std::uint32_t* free = side == Side::Buy ? bidFree_.get() : askFree_.get();
    PriceLevel* levels = side == Side::Buy ? bidLevels_.get() : askLevels_.get();
    std::uint32_t* index = side == Side::Buy ? bidIndex_.get() : askIndex_.get();
    // Occupied levels cannot exceed resting orders, and the order about to rest
    // is not counted yet, so a free slot remains. See docs/DESIGN.md.
    assert(top > 0);
    const std::uint32_t slot = free[--top];
    index[tick] = slot + 1u;
    PriceLevel& level = levels[slot];
    level.head = kNilOrder;
    level.tail = kNilOrder;
    level.count = 0;
    level.total = 0;
    level.tick = tick;
    Occupancy& occ = side == Side::Buy ? bidOcc_ : askOcc_;
    occ.set(tick);
    if (side == Side::Buy) {
        if (bestBid_ == Occupancy::npos || tick > bestBid_) {
            bestBid_ = tick;
        }
    } else if (bestAsk_ == Occupancy::npos || tick < bestAsk_) {
        bestAsk_ = tick;
    }
    return level;
}

inline void OrderBook::recycleLevel(Side side, std::uint32_t tick) noexcept {
    std::uint32_t* index = side == Side::Buy ? bidIndex_.get() : askIndex_.get();
    const std::uint32_t slot = index[tick];
    index[tick] = 0;
    std::uint32_t& top = side == Side::Buy ? bidFreeTop_ : askFreeTop_;
    std::uint32_t* free = side == Side::Buy ? bidFree_.get() : askFree_.get();
    free[top++] = slot - 1u;
    Occupancy& occ = side == Side::Buy ? bidOcc_ : askOcc_;
    const bool wasBest = side == Side::Buy ? tick == bestBid_ : tick == bestAsk_;
    occ.clear(tick);
    if (!wasBest) {
        return;
    }
    if (side == Side::Buy) {
        bestBid_ = occ.prev(tick);
    } else {
        bestAsk_ = occ.next(tick);
    }
}

inline void OrderBook::unlinkFull(Order* order) noexcept {
    const Side side = static_cast<Side>(order->side);
    const std::uint32_t tick = order->tick;
    PriceLevel& level = *tryLevel(side, tick);
    level.total -= order->openQty;
    resting_ -= order->openQty;
    unlink(level, slotOf(order));
    --live_;
    if (level.total == 0) {
        recycleLevel(side, tick);
    }
}

inline void OrderBook::rest(Order* order) noexcept {
    PriceLevel& level = createLevel(static_cast<Side>(order->side), order->tick);
    linkBack(level, slotOf(order));
    level.total += order->openQty;
    resting_ += order->openQty;
    byId_[order->id] = slotOf(order) + 1u;
    order->live = 1;
    ++live_;
}

inline Quantity OrderBook::available(Side aggressor, bool limited, Price limit) const noexcept {
    Quantity sum = 0;
    std::uint32_t tick = aggressor == Side::Buy ? bestAsk_ : bestBid_;
    while (tick != Occupancy::npos) {
        const Price px = indexToPrice(config_, tick);
        if (limited) {
            if (aggressor == Side::Buy && px.raw() > limit.raw()) {
                break;
            }
            if (aggressor == Side::Ask && px.raw() < limit.raw()) {
                break;
            }
        }
        const PriceLevel* level = tryLevel(aggressor == Side::Buy ? Side::Ask : Side::Buy, tick);
        const Quantity add = level != nullptr ? level->total : 0;
        if (sum > Quantity{0} - 1u - add) {
            return static_cast<Quantity>(-1);
        }
        sum += add;
        tick = aggressor == Side::Buy ? askOcc_.next(tick) : bidOcc_.prev(tick);
    }
    return sum;
}

template <typename Sink>
void OrderBook::fillMaker(Order* maker, Quantity fill, Side takerSide, OrderId takerId,
                          std::uint64_t sequence, Sink&& sink) {
    const Side makerSide = static_cast<Side>(maker->side);
    const std::uint32_t tick = maker->tick;
    const Price price = priceOf(*maker);
    const OrderId makerId = maker->id;
    PriceLevel& level = *tryLevel(makerSide, tick);
    maker->openQty -= fill;
    level.total -= fill;
    resting_ -= fill;
    executed_ += fill;
    sink.on(Event::trade(sequence, takerSide, price, fill, makerId, takerId));
    if (maker->openQty != 0) {
        return;
    }
    unlink(level, slotOf(maker));
    byId_[makerId] = 0;
    maker->live = 0;
    --live_;
    release(maker);
    if (level.total == 0) {
        recycleLevel(makerSide, tick);
    }
}

template <typename Sink>
void OrderBook::take(Side aggressor, bool limited, Price limit, OrderId takerId,
                     std::uint64_t sequence, Quantity& remaining, Sink&& sink) {
    const Side makerSide = oppositeSide(aggressor);
    while (remaining > 0) {
        const std::uint32_t best = aggressor == Side::Buy ? bestAsk_ : bestBid_;
        if (best == Occupancy::npos) [[unlikely]] {
            return;
        }
        const Price price = indexToPrice(config_, best);
        if (limited) {
            if (aggressor == Side::Buy && price.raw() > limit.raw()) {
                return;
            }
            if (aggressor == Side::Ask && price.raw() < limit.raw()) {
                return;
            }
        }
        PriceLevel* level = tryLevel(makerSide, best);
        Order* maker = &orders_[level->head];
        const Quantity fill = remaining < maker->openQty ? remaining : maker->openQty;
        remaining -= fill;
        fillMaker(maker, fill, aggressor, takerId, sequence, sink);
    }
}

template <typename Sink>
void OrderBook::reprice(Order* order, Price newPrice, std::uint32_t newTick, Quantity newQty,
                        std::uint64_t sequence, Sink&& sink) {
    const Side side = static_cast<Side>(order->side);
    const OrderId id = order->id;
    pulled_ += order->openQty;
    unlinkFull(order);
    admitted_ += newQty;
    order->id = static_cast<std::uint32_t>(id);
    order->side = static_cast<std::uint8_t>(side);
    order->tick = newTick;
    order->openQty = newQty;
    Quantity remaining = newQty;
    take(side, true, newPrice, id, sequence, remaining, sink);
    order->openQty = remaining;
    if (remaining > 0) {
        rest(order);
    } else {
        byId_[id] = 0;
        order->live = 0;
        release(order);
    }
    sink.on(Event::modify(sequence, side, id, newPrice, newQty));
}

template <typename Sink>
bool OrderBook::prepareModify(const ModifyRequest& request, Sink&& sink, Order*& order,
                              std::uint32_t& tick) {
    order = find(request.id);
    if (order == nullptr) {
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
    return true;
}

template <typename Sink>
void OrderBook::add(const NewOrder& order, Sink&& sink) {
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
    if (byId_[order.id] != 0) {
        sink.on(Event::reject(order.sequence, order.id, RejectReason::DuplicateId));
        return;
    }
    const bool rests = !market && order.tif == TimeInForce::GTC;
    if (rests && orderFreeTop_ == 0) {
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
        Order* resting = acquire();
        resting->id = static_cast<std::uint32_t>(order.id);
        resting->side = static_cast<std::uint8_t>(order.side);
        resting->openQty = remaining;
        resting->tick = tick;
        rest(resting);
        return;
    }
    pulled_ += remaining;
    sink.on(Event::cancel(order.sequence, order.side, order.id, ackPrice, remaining));
}

template <typename Sink>
void OrderBook::cancel(const CancelRequest& request, Sink&& sink) {
    static_assert(noexcept(std::declval<Sink&>().on(std::declval<const Event&>())),
                  "event sink must not throw");
    Order* order = find(request.id);
    if (order == nullptr) {
        sink.on(Event::reject(request.sequence, request.id, RejectReason::UnknownOrder));
        return;
    }
    const Side side = static_cast<Side>(order->side);
    const OrderId id = order->id;
    const Price price = priceOf(*order);
    const Quantity quantity = order->openQty;
    pulled_ += quantity;
    unlinkFull(order);
    byId_[id] = 0;
    release(order);
    sink.on(Event::cancel(request.sequence, side, id, price, quantity));
}

template <typename Sink>
void OrderBook::modify(const ModifyRequest& request, Sink&& sink) {
    static_assert(noexcept(std::declval<Sink&>().on(std::declval<const Event&>())),
                  "event sink must not throw");
    Order* order = nullptr;
    std::uint32_t tick = 0;
    if (!prepareModify(request, sink, order, tick)) {
        return;
    }
    const Price current = priceOf(*order);
    const Side side = static_cast<Side>(order->side);
    if (request.price == current && request.quantity < order->openQty) {
        const Quantity delta = order->openQty - request.quantity;
        PriceLevel& level = *tryLevel(side, order->tick);
        order->openQty = request.quantity;
        level.total -= delta;
        resting_ -= delta;
        pulled_ += delta;
        sink.on(Event::modify(request.sequence, side, order->id, current, request.quantity));
        return;
    }
    if (request.price == current && request.quantity == order->openQty) {
        sink.on(Event::modify(request.sequence, side, order->id, current, request.quantity));
        return;
    }
    reprice(order, request.price, tick, request.quantity, request.sequence, sink);
}

template <typename Sink>
void OrderBook::replace(const ModifyRequest& request, Sink&& sink) {
    static_assert(noexcept(std::declval<Sink&>().on(std::declval<const Event&>())),
                  "event sink must not throw");
    Order* order = nullptr;
    std::uint32_t tick = 0;
    if (!prepareModify(request, sink, order, tick)) {
        return;
    }
    reprice(order, request.price, tick, request.quantity, request.sequence, sink);
}

inline Quote OrderBook::bestBid() const noexcept {
    if (bestBid_ == Occupancy::npos) {
        return {};
    }
    return Quote{true, indexToPrice(config_, bestBid_)};
}

inline Quote OrderBook::bestAsk() const noexcept {
    if (bestAsk_ == Occupancy::npos) {
        return {};
    }
    return Quote{true, indexToPrice(config_, bestAsk_)};
}

inline Quantity OrderBook::depthAt(Side side, Price price) const noexcept {
    std::uint32_t tick = 0;
    if (!priceToIndex(config_, price, tick)) {
        return 0;
    }
    const PriceLevel* level = tryLevel(side, tick);
    return level != nullptr ? level->total : 0;
}

inline Volume OrderBook::volume() const noexcept {
    return Volume{admitted_, executed_, pulled_, resting_};
}

template <typename Fn>
void OrderBook::visit(Fn&& fn) const {
    for (std::uint32_t tick = bestBid_; tick != Occupancy::npos; tick = bidOcc_.prev(tick)) {
        const PriceLevel* level = tryLevel(Side::Buy, tick);
        if (level == nullptr) {
            continue;
        }
        for (std::uint32_t slot = level->head; slot != kNilOrder; slot = orders_[slot].next) {
            const Order& order = orders_[slot];
            fn(Side::Buy, priceOf(order), order.id, order.openQty);
        }
    }
    for (std::uint32_t tick = bestAsk_; tick != Occupancy::npos; tick = askOcc_.next(tick)) {
        const PriceLevel* level = tryLevel(Side::Ask, tick);
        if (level == nullptr) {
            continue;
        }
        for (std::uint32_t slot = level->head; slot != kNilOrder; slot = orders_[slot].next) {
            const Order& order = orders_[slot];
            fn(Side::Ask, priceOf(order), order.id, order.openQty);
        }
    }
}

inline AuditStatus OrderBook::audit() const noexcept {
    if (!volume().conserved()) {
        return AuditStatus::Conservation;
    }
    if (bestBid_ != bidOcc_.highest() || bestAsk_ != askOcc_.lowest()) {
        return AuditStatus::BestPrice;
    }
    if (bestBid_ != Occupancy::npos && bestAsk_ != Occupancy::npos &&
        indexToPrice(config_, bestBid_).raw() >= indexToPrice(config_, bestAsk_).raw()) {
        return AuditStatus::Crossed;
    }

    auto occupied = [](const Occupancy& occ, std::uint32_t limit) -> std::uint32_t {
        std::uint32_t n = 0;
        for (std::uint32_t tick = occ.lowest(); tick != Occupancy::npos && n <= limit;
             tick = occ.next(tick)) {
            ++n;
        }
        return n;
    };
    auto walked = [](std::uint32_t best, const Occupancy& occ, bool downward,
                     std::uint32_t limit) -> std::uint32_t {
        std::uint32_t n = 0;
        for (std::uint32_t tick = best; tick != Occupancy::npos && n <= limit;
             tick = downward ? occ.prev(tick) : occ.next(tick)) {
            ++n;
        }
        return n;
    };
    if (walked(bestBid_, bidOcc_, true, config_.maxOrders) !=
            occupied(bidOcc_, config_.maxOrders) ||
        walked(bestAsk_, askOcc_, false, config_.maxOrders) !=
            occupied(askOcc_, config_.maxOrders)) {
        return AuditStatus::Occupancy;
    }

    std::uint32_t epoch = ++auditEpoch_;
    if (epoch == 0) {
        for (std::uint32_t i = 0; i < config_.maxOrders; ++i) {
            orders_[i].auditMark = 0;
        }
        epoch = ++auditEpoch_;
    }

    std::uint32_t seen = 0;
    auto checkSide = [&](Side side) -> AuditStatus {
        const bool buy = side == Side::Buy;
        const std::uint32_t best = buy ? bestBid_ : bestAsk_;
        const Occupancy& occ = buy ? bidOcc_ : askOcc_;
        std::uint32_t guard = 0;
        for (std::uint32_t tick = best; tick != Occupancy::npos;
             tick = buy ? occ.prev(tick) : occ.next(tick)) {
            if (++guard > config_.maxOrders) {
                return AuditStatus::Link;
            }
            const PriceLevel* level = tryLevel(side, tick);
            if (level == nullptr || !occ.test(tick) || level->tick != tick) {
                return AuditStatus::Occupancy;
            }
            Quantity sum = 0;
            std::uint32_t count = 0;
            std::uint32_t prevSlot = kNilOrder;
            for (std::uint32_t slot = level->head; slot != kNilOrder;) {
                Order* order = &orders_[slot];
                if (++count > config_.maxOrders) {
                    return AuditStatus::Link;
                }
                if (order->prev != prevSlot || order->live == 0 || order->openQty == 0 ||
                    static_cast<Side>(order->side) != side || order->tick != tick ||
                    byId_[order->id] != slot + 1u) {
                    return AuditStatus::Link;
                }
                order->auditMark = epoch;
                sum += order->openQty;
                ++seen;
                prevSlot = slot;
                slot = order->next;
            }
            if (level->tail != prevSlot || level->count != count || level->total != sum) {
                return AuditStatus::LevelTotal;
            }
        }
        return AuditStatus::Ok;
    };
    if (const AuditStatus status = checkSide(Side::Buy); status != AuditStatus::Ok) {
        return status;
    }
    if (const AuditStatus status = checkSide(Side::Ask); status != AuditStatus::Ok) {
        return status;
    }
    if (seen != live_) {
        return AuditStatus::IdMap;
    }
    if (config_.maxOrderId <= 100000u) {
        for (OrderId id = 1; id <= config_.maxOrderId; ++id) {
            const std::uint32_t slot = byId_[id];
            if (slot == 0) {
                continue;
            }
            const Order* order = &orders_[slot - 1u];
            if (order->auditMark != epoch || order->id != id || order->live == 0) {
                return AuditStatus::IdMap;
            }
        }
    }
    Quantity resting = 0;
    visit([&](Side, Price, OrderId, Quantity qty) { resting += qty; });
    if (resting != resting_) {
        return AuditStatus::Conservation;
    }
    return AuditStatus::Ok;
}

}  // namespace ledgerline
