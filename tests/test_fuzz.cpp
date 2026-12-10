#include "ledgerline/order_book.hpp"
#include "ledgerline/reference_book.hpp"

#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using namespace ledgerline;

BookConfig fuzzCfg() {
    BookConfig config;
    config.minPrice = Price::fromRaw(0);
    config.tickCount = 96;
    config.maxOrders = 40;
    config.maxOrderId = 48;
    return config;
}

struct Rec {
    std::vector<Event> ev;
    bool overflow = false;
    Rec() { ev.reserve(128); }
    void on(const Event& event) noexcept {
        if (ev.size() == ev.capacity()) {
            overflow = true;
            return;
        }
        ev.push_back(event);
    }
};

struct Row {
    Side side;
    Price price;
    OrderId id;
    Quantity qty;
    bool operator==(const Row&) const = default;
};

template <typename Book>
std::vector<Row> snap(const Book& book) {
    std::vector<Row> rows;
    book.visit([&](Side side, Price price, OrderId id, Quantity qty) {
        rows.push_back(Row{side, price, id, qty});
    });
    return rows;
}

template <typename Fn>
std::string diverge(OrderBook& fast, ReferenceBook& ref, Fn&& fn) {
    Rec a;
    Rec b;
    fn(fast, a);
    fn(ref, b);
    if (a.overflow || b.overflow) {
        return "overflow";
    }
    if (a.ev != b.ev) {
        return "events";
    }
    if (snap(fast) != snap(ref) || !(fast.volume() == ref.volume()) ||
        !(fast.bestBid() == ref.bestBid()) || !(fast.bestAsk() == ref.bestAsk()) ||
        fast.audit() != AuditStatus::Ok || ref.audit() != AuditStatus::Ok ||
        !fast.volume().conserved()) {
        return "state";
    }
    return {};
}

}  // namespace

TEST(Fuzz, AdversarialScripts) {
    const std::int64_t prices[] = {0, 1, 2, 63, 64, 65, 95};
    int ops = 0;
    for (std::int64_t px : prices) {
        OrderBook fast(fuzzCfg());
        ReferenceBook ref(fuzzCfg());
        auto check = [&](auto&& fn) {
            ++ops;
            const auto why = diverge(fast, ref, fn);
            ASSERT_TRUE(why.empty()) << why << " px=" << px << " op=" << ops;
        };
        check([&](auto& book, Rec& s) {
            book.add(NewOrder{1, 1, Side::Buy, Price::fromRaw(px), 5, OrderType::Limit,
                              TimeInForce::GTC},
                     s);
        });
        check([&](auto& book, Rec& s) {
            book.add(NewOrder{2, 2, Side::Buy, Price::fromRaw(px), 5, OrderType::Limit,
                              TimeInForce::GTC},
                     s);
        });
        check([&](auto& book, Rec& s) {
            book.add(NewOrder{3, 3, Side::Ask, Price::fromRaw(px), 3, OrderType::Limit,
                              TimeInForce::IOC},
                     s);
        });
        check([&](auto& book, Rec& s) {
            book.add(NewOrder{4, 4, Side::Ask, Price::fromRaw(px), 100, OrderType::Limit,
                              TimeInForce::FOK},
                     s);
        });
        check([&](auto& book, Rec& s) {
            book.add(NewOrder{5, 5, Side::Ask, Price::fromRaw(px), 1, OrderType::Market,
                              TimeInForce::IOC},
                     s);
        });
        check([&](auto& book, Rec& s) {
            book.modify(ModifyRequest{6, 1, Price::fromRaw(px), 1}, s);
        });
        check([&](auto& book, Rec& s) {
            book.replace(ModifyRequest{7, 2, Price::fromRaw(px == 95 ? 94 : px + 1), 4}, s);
        });
        check([&](auto& book, Rec& s) { book.cancel(CancelRequest{8, 1}, s); });
        check([&](auto& book, Rec& s) { book.cancel(CancelRequest{9, 1}, s); });
        check([&](auto& book, Rec& s) {
            book.add(NewOrder{10, 1, Side::Buy, Price::fromRaw(px), 2, OrderType::Limit,
                              TimeInForce::GTC},
                     s);
        });
    }
    EXPECT_GT(ops, 0);
}

TEST(Fuzz, RandomDifferential) {
    constexpr int kSeeds = 20;
    constexpr int kOps = 5000;
    std::uint64_t applied = 0;
    for (int seed = 1; seed <= kSeeds; ++seed) {
        OrderBook fast(fuzzCfg());
        ReferenceBook ref(fuzzCfg());
        const auto mixed =
            static_cast<std::uint64_t>(seed) * static_cast<std::uint64_t>(0x9e3779b97f4a7c15ULL);
        std::mt19937_64 rng(mixed);
        std::uniform_int_distribution<int> roll(0, 99);
        std::uniform_int_distribution<int> priceRoll(0, 47);
        std::uniform_int_distribution<int> qtyRoll(1, 6);
        std::uniform_int_distribution<int> idRoll(1, 36);
        std::uniform_int_distribution<int> tifRoll(0, 2);
        for (int step = 0; step < kOps; ++step) {
            const int kind = roll(rng);
            const auto seq = static_cast<std::uint64_t>(applied + 1);
            std::string why;
            if (kind < 55) {
                NewOrder order;
                order.sequence = seq;
                order.id = static_cast<OrderId>(idRoll(rng));
                order.side = (roll(rng) & 1) != 0 ? Side::Buy : Side::Ask;
                order.price = Price::fromRaw(priceRoll(rng));
                order.quantity = static_cast<Quantity>(qtyRoll(rng));
                order.type = OrderType::Limit;
                const int tif = tifRoll(rng);
                order.tif = tif == 0   ? TimeInForce::GTC
                            : tif == 1 ? TimeInForce::IOC
                                       : TimeInForce::FOK;
                why = diverge(fast, ref, [&](auto& book, Rec& sink) { book.add(order, sink); });
            } else if (kind < 75) {
                CancelRequest request{seq, static_cast<OrderId>(idRoll(rng))};
                why =
                    diverge(fast, ref, [&](auto& book, Rec& sink) { book.cancel(request, sink); });
            } else if (kind < 90) {
                ModifyRequest request{seq, static_cast<OrderId>(idRoll(rng)),
                                      Price::fromRaw(priceRoll(rng)),
                                      static_cast<Quantity>(qtyRoll(rng))};
                why =
                    diverge(fast, ref, [&](auto& book, Rec& sink) { book.modify(request, sink); });
            } else {
                NewOrder order;
                order.sequence = seq;
                order.id = static_cast<OrderId>(idRoll(rng));
                order.side = (roll(rng) & 1) != 0 ? Side::Buy : Side::Ask;
                order.quantity = static_cast<Quantity>(qtyRoll(rng));
                order.type = OrderType::Market;
                order.tif = (roll(rng) & 1) != 0 ? TimeInForce::IOC : TimeInForce::FOK;
                why = diverge(fast, ref, [&](auto& book, Rec& sink) { book.add(order, sink); });
            }
            ++applied;
            ASSERT_TRUE(why.empty()) << why << " seed=" << seed << " step=" << step;
        }
    }
    std::cout << "differential_ops " << applied << '\n';
    EXPECT_EQ(applied, static_cast<std::uint64_t>(kSeeds) * static_cast<std::uint64_t>(kOps));
}
