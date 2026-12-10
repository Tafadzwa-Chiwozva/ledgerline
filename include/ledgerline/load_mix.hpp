#pragma once

// Steady-state message mix for the open-loop latency harness.
//
// The flash1 generator is the throughput workload. This mix is the latency
// workload: passive adds, one-lot IOC takes, cancels, and modifies, balanced
// so a prefilled book neither drains nor explodes.
//   45% passive GTC add
//    8% IOC take of one lot
//   37% cancel of a resting order
//    8% replace (qty + 1 and one tick toward the mid, still passive)
//    2% in-place size decrease, which keeps priority
// Prices sit in a 32-level band around kMixMid. That band fits a 256-tick
// window and the 2,000,000-tick window. Generation is not on the clock.

#include "ledgerline/config.hpp"
#include "ledgerline/messages.hpp"

#include <cstdint>
#include <deque>
#include <random>
#include <vector>

namespace ledgerline {

inline constexpr std::int64_t kMixMid = 33504;
inline constexpr int kMixLevels = 32;

struct MixCommand {
    enum class Op : std::uint8_t { Add, Cancel, Modify, Replace };

    Op op = Op::Add;
    Side side = Side::Buy;
    TimeInForce tif = TimeInForce::GTC;
    OrderId id = INVALID_ORDER_ID;
    std::int64_t price = 0;
    Quantity quantity = 0;
};

struct MixStream {
    std::vector<MixCommand> prefill;
    std::vector<MixCommand> measured;
    std::uint32_t expectedLive = 0;
};

struct CountSink {
    std::uint64_t events = 0;
    void on(const Event&) noexcept { ++events; }
};

template <typename Book>
void applyMix(Book& book, const MixCommand& command, std::uint64_t sequence, CountSink& sink) {
    switch (command.op) {
        case MixCommand::Op::Add: {
            NewOrder order;
            order.sequence = sequence;
            order.id = command.id;
            order.side = command.side;
            order.price = Price::fromRaw(command.price);
            order.quantity = command.quantity;
            order.type = OrderType::Limit;
            order.tif = command.tif;
            book.add(order, sink);
            break;
        }
        case MixCommand::Op::Cancel:
            book.cancel(CancelRequest{sequence, command.id}, sink);
            break;
        case MixCommand::Op::Modify:
        case MixCommand::Op::Replace: {
            ModifyRequest request;
            request.sequence = sequence;
            request.id = command.id;
            request.price = Price::fromRaw(command.price);
            request.quantity = command.quantity;
            if (command.op == MixCommand::Op::Modify) {
                book.modify(request, sink);
            } else {
                book.replace(request, sink);
            }
            break;
        }
    }
}

// Mirrors the book's resting set for this mix so cancels name live ids.
// It is not an oracle. tests/test_latency.cpp checks the two books agree
// and that the live count matches this simulator.
class MixBook {
public:
    explicit MixBook(std::int64_t mid) : mid_(mid) {}

    [[nodiscard]] std::uint32_t live() const noexcept {
        return static_cast<std::uint32_t>(live_.size());
    }

    [[nodiscard]] OrderId anyLive(std::uint64_t salt) const { return live_[salt % live_.size()]; }

    MixCommand addPassive(OrderId id, Side side, int level, Quantity qty) {
        grow(id);
        Order& order = orders_[id];
        order.level = level;
        order.side = side;
        order.qty = qty;
        order.gen = 1;
        order.live = true;
        enqueue(id);
        remember(id);
        return describe(MixCommand::Op::Add, id, TimeInForce::GTC);
    }

    MixCommand addTake(OrderId id, Side side) {
        grow(id);
        consume(oppositeSide(side), 1);
        const std::int64_t price =
            side == Side::Buy ? mid_ + kMixLevels + 2 : mid_ - (kMixLevels + 2);
        return MixCommand{MixCommand::Op::Add, side, TimeInForce::IOC, id, price, 1};
    }

    MixCommand cancelId(OrderId id) {
        MixCommand command = describe(MixCommand::Op::Cancel, id, TimeInForce::GTC);
        forget(id);
        return command;
    }

    MixCommand replaceId(OrderId id) {
        Order& order = orders_[id];
        if (order.level > 0) {
            --order.level;
        }
        ++order.qty;
        ++order.gen;
        enqueue(id);
        return describe(MixCommand::Op::Replace, id, TimeInForce::GTC);
    }

    MixCommand shrinkId(OrderId id) {
        Order& order = orders_[id];
        if (order.qty <= 1) {
            return replaceId(id);
        }
        --order.qty;
        return describe(MixCommand::Op::Modify, id, TimeInForce::GTC);
    }

private:
    struct Order {
        int level = 0;
        Side side = Side::Buy;
        Quantity qty = 0;
        std::uint32_t gen = 0;
        bool live = false;
    };
    struct QItem {
        OrderId id = 0;
        std::uint32_t gen = 0;
    };

    void grow(OrderId id) {
        if (orders_.size() <= id) {
            orders_.resize(static_cast<std::size_t>(id) + 1u);
            pos_.resize(static_cast<std::size_t>(id) + 1u);
        }
    }

    void remember(OrderId id) {
        pos_[id] = static_cast<std::uint32_t>(live_.size());
        live_.push_back(id);
    }

    void forget(OrderId id) {
        Order& order = orders_[id];
        if (!order.live) {
            return;
        }
        order.live = false;
        const std::uint32_t pos = pos_[id];
        const OrderId back = live_.back();
        live_[pos] = back;
        pos_[back] = pos;
        live_.pop_back();
    }

    std::deque<QItem>& queue(Side side, int level) {
        return side == Side::Buy ? bids_[level] : asks_[level];
    }

    void enqueue(OrderId id) {
        const Order& order = orders_[id];
        queue(order.side, order.level).push_back(QItem{id, order.gen});
    }

    int best(Side side) {
        for (int level = 0; level < kMixLevels; ++level) {
            auto& q = queue(side, level);
            while (!q.empty()) {
                const QItem item = q.front();
                const Order& order = orders_[item.id];
                if (order.live && order.gen == item.gen) {
                    return level;
                }
                q.pop_front();
            }
        }
        return -1;
    }

    void consume(Side makerSide, Quantity qty) {
        while (qty > 0) {
            const int level = best(makerSide);
            if (level < 0) {
                return;
            }
            auto& q = queue(makerSide, level);
            const OrderId id = q.front().id;
            Order& maker = orders_[id];
            const Quantity fill = qty < maker.qty ? qty : maker.qty;
            maker.qty -= fill;
            qty -= fill;
            if (maker.qty == 0) {
                q.pop_front();
                forget(id);
            }
        }
    }

    MixCommand describe(MixCommand::Op op, OrderId id, TimeInForce tif) const {
        const Order& order = orders_[id];
        const std::int64_t price =
            order.side == Side::Buy ? mid_ - 1 - order.level : mid_ + 1 + order.level;
        return MixCommand{op, order.side, tif, id, price, order.qty};
    }

    std::int64_t mid_ = 0;
    std::vector<Order> orders_;
    std::vector<std::uint32_t> pos_;
    std::vector<OrderId> live_;
    std::deque<QItem> bids_[kMixLevels]{};
    std::deque<QItem> asks_[kMixLevels]{};
};

inline MixStream buildMix(std::uint64_t seed, std::size_t measured, int ordersPerLevel) {
    MixBook sim(kMixMid);
    MixStream stream;
    OrderId next = 1;
    stream.prefill.reserve(static_cast<std::size_t>(kMixLevels * ordersPerLevel * 2));
    for (int level = 0; level < kMixLevels; ++level) {
        for (int n = 0; n < ordersPerLevel; ++n) {
            stream.prefill.push_back(sim.addPassive(next++, Side::Buy, level, 2));
            stream.prefill.push_back(sim.addPassive(next++, Side::Ask, level, 2));
        }
    }

    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> roll(0, 999);
    std::uniform_int_distribution<int> levelRoll(0, kMixLevels - 1);
    std::uniform_int_distribution<int> sideRoll(0, 1);
    stream.measured.reserve(measured);
    auto sideOf = [&] { return sideRoll(rng) == 0 ? Side::Buy : Side::Ask; };
    for (std::size_t i = 0; i < measured; ++i) {
        const int ticket = roll(rng);
        if (sim.live() < 500 || (sim.live() <= 120000 && ticket < 450)) {
            stream.measured.push_back(sim.addPassive(next++, sideOf(), levelRoll(rng), 2));
            continue;
        }
        if (sim.live() > 120000 || ticket < 900) {
            if (ticket < 530) {
                stream.measured.push_back(sim.addTake(next++, sideOf()));
            } else {
                stream.measured.push_back(sim.cancelId(sim.anyLive(rng())));
            }
            continue;
        }
        const OrderId id = sim.anyLive(rng());
        if (ticket >= 980) {
            stream.measured.push_back(sim.shrinkId(id));
        } else {
            stream.measured.push_back(sim.replaceId(id));
        }
    }
    stream.expectedLive = sim.live();
    return stream;
}

inline BookConfig mixConfig(bool tight, std::uint64_t maxOrderId) {
    BookConfig config;
    if (tight) {
        config.minPrice = Price::fromRaw(kMixMid - 128);
        config.tickCount = 256;
    } else {
        config.minPrice = Price::fromRaw(0);
        config.tickCount = 2'000'000;
    }
    config.maxOrders = 200'000;
    config.maxOrderId = maxOrderId;
    return config;
}

}  // namespace ledgerline
