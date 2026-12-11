#include "ledgerline/canonical.hpp"
#include "ledgerline/intrusive_list.hpp"
#include "ledgerline/occupancy.hpp"
#include "ledgerline/order_book.hpp"
#include "ledgerline/reference_book.hpp"
#include "ledgerline/replay.hpp"
#include "ledgerline/sha256.hpp"

#include <cstdint>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using namespace ledgerline;

BookConfig cfg() {
    BookConfig config;
    config.minPrice = Price::fromRaw(0);
    config.tickCount = 128;
    config.maxOrders = 32;
    config.maxOrderId = 64;
    return config;
}

struct Rec {
    std::vector<Event> ev;
    bool overflow = false;
    explicit Rec(std::size_t n = 64) { ev.reserve(n); }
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

std::string dump(const std::vector<Event>& events) {
    std::string out;
    for (const Event& event : events) {
        out += std::to_string(static_cast<int>(event.kind)) + "," + std::to_string(event.sequence) +
               ",id=" + std::to_string(event.orderId) + ",px=" + std::to_string(event.price.raw()) +
               ",qty=" + std::to_string(event.quantity) +
               ",maker=" + std::to_string(event.makerId) +
               ",taker=" + std::to_string(event.takerId) +
               ",reason=" + std::to_string(static_cast<int>(event.reason)) + "\n";
    }
    return out;
}

template <typename Fn>
std::string diverge(OrderBook& fast, ReferenceBook& ref, Fn&& fn) {
    Rec a;
    Rec b;
    fn(fast, a);
    fn(ref, b);
    if (a.overflow || b.overflow) {
        return "event log overflow";
    }
    if (a.ev != b.ev) {
        return "events\nfast:\n" + dump(a.ev) + "ref:\n" + dump(b.ev);
    }
    if (snap(fast) != snap(ref)) {
        return "book state";
    }
    if (!(fast.volume() == ref.volume())) {
        return "volume";
    }
    if (!(fast.bestBid() == ref.bestBid()) || !(fast.bestAsk() == ref.bestAsk())) {
        return "bbo";
    }
    if (fast.audit() != AuditStatus::Ok) {
        return "fast audit " + std::to_string(static_cast<int>(fast.audit()));
    }
    if (ref.audit() != AuditStatus::Ok) {
        return "ref audit " + std::to_string(static_cast<int>(ref.audit()));
    }
    if (!fast.volume().conserved()) {
        return "conservation";
    }
    return {};
}

NewOrder limit(std::uint64_t seq, OrderId id, Side side, std::int64_t px, Quantity qty,
               TimeInForce tif = TimeInForce::GTC) {
    NewOrder order;
    order.sequence = seq;
    order.id = id;
    order.side = side;
    order.price = Price::fromRaw(px);
    order.quantity = qty;
    order.tif = tif;
    return order;
}

}  // namespace

TEST(Sha256, KnownVectors) {
    EXPECT_EQ(Sha256{}.hex(), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    Sha256 sha;
    sha.update("abc");
    EXPECT_EQ(sha.hex(), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Occupancy, MatchesSet) {
    Occupancy bits(200);
    std::set<std::uint32_t> truth;
    auto expect = [&] {
        EXPECT_EQ(bits.highest(), truth.empty() ? Occupancy::npos : *truth.rbegin());
        EXPECT_EQ(bits.lowest(), truth.empty() ? Occupancy::npos : *truth.begin());
        for (std::uint32_t i = 0; i < 200; ++i) {
            const bool on = truth.count(i) != 0;
            EXPECT_EQ(bits.test(i), on);
            std::uint32_t prev = Occupancy::npos;
            for (auto it = truth.rbegin(); it != truth.rend(); ++it) {
                if (*it < i) {
                    prev = *it;
                    break;
                }
            }
            EXPECT_EQ(bits.prev(i), prev);
            auto nxt = truth.upper_bound(i);
            EXPECT_EQ(bits.next(i), nxt == truth.end() ? Occupancy::npos : *nxt);
        }
    };
    expect();
    const std::uint32_t script[] = {0, 63, 64, 65, 127, 128, 199, 70, 1, 63};
    for (std::uint32_t i : script) {
        bits.set(i);
        truth.insert(i);
        expect();
    }
    for (std::uint32_t i : script) {
        bits.clear(i);
        truth.erase(i);
        expect();
    }
    bits.set(0);
    bits.set(199);
    bits.clear(0);
    EXPECT_EQ(bits.lowest(), 199u);
    EXPECT_EQ(bits.prev(199), Occupancy::npos);
    EXPECT_EQ(bits.next(199), Occupancy::npos);
}

TEST(IntrusiveList, Fifo) {
    struct Node {
        IntrusiveListNode<Node> hook{};
        int value = 0;
    };
    Node a{{}, 1};
    Node b{{}, 2};
    Node c{{}, 3};
    IntrusiveList<Node, &Node::hook> list;
    list.pushBack(&a);
    list.pushBack(&b);
    list.pushBack(&c);
    EXPECT_EQ(list.size(), 3u);
    list.remove(&b);
    EXPECT_EQ(list.front()->value, 1);
    EXPECT_EQ(list.back()->value, 3);
    EXPECT_EQ(list.front()->hook.next->value, 3);
    list.remove(&a);
    EXPECT_EQ(list.front()->value, 3);
    list.remove(&c);
    EXPECT_TRUE(list.empty());
}

TEST(Book, PriceTimeAndSweep) {
    OrderBook fast(cfg());
    ReferenceBook ref(cfg());
    auto check = [&](auto&& fn) {
        const auto why = diverge(fast, ref, fn);
        ASSERT_TRUE(why.empty()) << why;
    };
    check([&](auto& book, Rec& sink) {
        book.add(limit(1, 1, Side::Ask, 10, 5), sink);
        book.add(limit(2, 2, Side::Ask, 10, 5), sink);
        book.add(limit(3, 3, Side::Ask, 11, 5), sink);
        book.add(limit(4, 4, Side::Buy, 11, 12), sink);
    });
    EXPECT_EQ(fast.depthAt(Side::Ask, Price::fromRaw(11)), 3u);
    EXPECT_EQ(fast.bestAsk().price.raw(), 11);
    EXPECT_FALSE(fast.bestBid().valid);
}

TEST(Book, PriorityOnModifyAndReplace) {
    OrderBook fast(cfg());
    ReferenceBook ref(cfg());
    auto check = [&](auto&& fn) {
        const auto why = diverge(fast, ref, fn);
        ASSERT_TRUE(why.empty()) << why;
    };
    check([&](auto& book, Rec& sink) {
        book.add(limit(1, 1, Side::Buy, 50, 10), sink);
        book.add(limit(2, 2, Side::Buy, 50, 10), sink);
        book.modify(ModifyRequest{3, 1, Price::fromRaw(50), 9}, sink);
        book.add(limit(4, 3, Side::Ask, 50, 10), sink);
    });
    // id 1 kept priority: 9 of the sell hit id 1, 1 hit id 2. id 2 rests 9.
    std::vector<Row> rows = snap(fast);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].id, 2u);
    EXPECT_EQ(rows[0].qty, 9u);

    OrderBook fast2(cfg());
    ReferenceBook ref2(cfg());
    auto check2 = [&](auto&& fn) {
        const auto why = diverge(fast2, ref2, fn);
        ASSERT_TRUE(why.empty()) << why;
    };
    check2([&](auto& book, Rec& sink) {
        book.add(limit(1, 1, Side::Buy, 50, 10), sink);
        book.add(limit(2, 2, Side::Buy, 50, 10), sink);
        book.modify(ModifyRequest{3, 1, Price::fromRaw(50), 11}, sink);
        book.add(limit(4, 3, Side::Ask, 50, 10), sink);
    });
    rows = snap(fast2);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].id, 1u);
    EXPECT_EQ(rows[0].qty, 11u);

    OrderBook fast3(cfg());
    ReferenceBook ref3(cfg());
    auto check3 = [&](auto&& fn) {
        const auto why = diverge(fast3, ref3, fn);
        ASSERT_TRUE(why.empty()) << why;
    };
    check3([&](auto& book, Rec& sink) {
        book.add(limit(1, 1, Side::Buy, 50, 10), sink);
        book.add(limit(2, 2, Side::Buy, 50, 10), sink);
        book.replace(ModifyRequest{3, 1, Price::fromRaw(50), 9}, sink);
        book.add(limit(4, 3, Side::Ask, 50, 10), sink);
    });
    rows = snap(fast3);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].id, 1u);
    EXPECT_EQ(rows[0].qty, 9u);
}

TEST(Book, IocFokMarketAndRejects) {
    OrderBook fast(cfg());
    ReferenceBook ref(cfg());
    auto check = [&](auto&& fn) {
        const auto why = diverge(fast, ref, fn);
        ASSERT_TRUE(why.empty()) << why;
    };
    check([&](auto& book, Rec& sink) {
        book.add(limit(1, 1, Side::Ask, 10, 4), sink);
        book.add(limit(2, 2, Side::Buy, 10, 10, TimeInForce::IOC), sink);
        book.add(limit(3, 3, Side::Buy, 10, 5, TimeInForce::FOK), sink);
        book.add(limit(4, 4, Side::Buy, 9, 4, TimeInForce::FOK), sink);
        NewOrder market;
        market.sequence = 5;
        market.id = 5;
        market.side = Side::Buy;
        market.quantity = 3;
        market.type = OrderType::Market;
        market.tif = TimeInForce::IOC;
        book.add(market, sink);
        book.add(limit(6, 1, Side::Buy, 10, 1), sink);
        book.cancel(CancelRequest{7, 99}, sink);
        book.cancel(CancelRequest{8, 0}, sink);
        book.modify(ModifyRequest{9, 99, Price::fromRaw(10), 1}, sink);
        book.add(limit(10, 6, Side::Buy, 10, 0), sink);
        book.add(limit(11, 7, Side::Buy, 500, 1), sink);
        book.add(limit(12, 8, Side::Buy, 10, 1), sink);
        book.add(limit(13, 8, Side::Buy, 10, 1), sink);
    });
    EXPECT_TRUE(fast.volume().conserved());
}

TEST(Book, GapAdvancesBest) {
    OrderBook fast(cfg());
    ReferenceBook ref(cfg());
    const auto why = diverge(fast, ref, [&](auto& book, Rec& sink) {
        book.add(limit(1, 1, Side::Buy, 70, 1), sink);
        book.add(limit(2, 2, Side::Buy, 1, 2), sink);
        book.add(limit(3, 3, Side::Ask, 71, 1), sink);
        book.cancel(CancelRequest{4, 1}, sink);
    });
    ASSERT_TRUE(why.empty()) << why;
    EXPECT_EQ(fast.bestBid().price.raw(), 1);
    EXPECT_EQ(fast.bestAsk().price.raw(), 71);
}

TEST(Book, BookFullLeavesState) {
    BookConfig config = cfg();
    config.maxOrders = 2;
    OrderBook fast(config);
    ReferenceBook ref(config);
    const auto why = diverge(fast, ref, [&](auto& book, Rec& sink) {
        book.add(limit(1, 1, Side::Buy, 5, 1), sink);
        book.add(limit(2, 2, Side::Buy, 4, 1), sink);
        book.add(limit(3, 3, Side::Buy, 3, 1), sink);
    });
    ASSERT_TRUE(why.empty()) << why;
    EXPECT_EQ(fast.liveOrders(), 2u);
}

TEST(Book, CanonicalHashIsStable) {
    OrderBook book(cfg());
    Sha256 sha;
    HashingSink sink{sha, 0};
    book.add(limit(1, 1, Side::Buy, 10, 5), sink);
    book.add(limit(2, 2, Side::Ask, 10, 2), sink);
    book.cancel(CancelRequest{3, 1}, sink);
    const std::string hex = sha.hex();
    OrderBook again(cfg());
    Sha256 sha2;
    HashingSink sink2{sha2, 0};
    again.add(limit(1, 1, Side::Buy, 10, 5), sink2);
    again.add(limit(2, 2, Side::Ask, 10, 2), sink2);
    again.cancel(CancelRequest{3, 1}, sink2);
    EXPECT_EQ(hex, sha2.hex());
    EXPECT_EQ(sink.count, sink2.count);
    // Frozen so a silent encoding or matching change fails CI.
    EXPECT_EQ(hex, "30672793cfffd5d680977beddda0e3ee27375db5024729fd7f8676dc6eb32923");
}

TEST(Replay, DemoFileIsDeterministic) {
    const std::string path = std::string(LEDGERLINE_SOURCE_DIR) + "/examples/demo.txt";
    BookConfig config;
    config.minPrice = Price::fromRaw(0);
    config.tickCount = 1000;
    config.maxOrders = 100;
    config.maxOrderId = 100;
    const ReplayResult a = replayFile(path, config, false);
    const ReplayResult b = replayFile(path, config, false);
    ASSERT_TRUE(a.ok()) << a.error;
    ASSERT_TRUE(b.ok()) << b.error;
    EXPECT_EQ(a.sha256, b.sha256);
    EXPECT_GT(a.commands, 0u);
    EXPECT_GT(a.events, 0u);
    EXPECT_EQ(a.sha256, "d050cb0f1341281bb989e494cf705bf977381ac7e1ac5247d942c5770a2de3dd");

    const std::string bin = "/tmp/ledgerline-demo.llob";
    std::ofstream out(bin, std::ios::binary);
    auto u8 = [&](unsigned v) { out.put(static_cast<char>(v)); };
    auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            u8((v >> (8 * i)) & 0xffu);
        }
    };
    auto u64 = [&](std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            u8(static_cast<unsigned>((v >> (8 * i)) & 0xffu));
        }
    };
    out.write("LLOB", 4);
    u32(1);
    u32(12);
    struct Rec {
        unsigned op, side, tif;
        std::uint64_t seq, id, qty;
        std::int64_t px;
    };
    const Rec recs[] = {
        {1, 0, 0, 1, 1, 8, 101}, {1, 0, 0, 2, 2, 5, 100},  {1, 1, 0, 3, 3, 4, 102},
        {1, 1, 1, 4, 4, 3, 101}, {1, 0, 2, 5, 5, 20, 102}, {1, 0, 0, 6, 6, 6, 102},
        {2, 0, 0, 7, 2, 0, 0},   {3, 0, 0, 8, 1, 4, 100},  {4, 0, 0, 9, 6, 2, 103},
        {2, 0, 0, 10, 6, 0, 0},  {2, 0, 0, 11, 6, 0, 0},   {5, 1, 1, 12, 7, 10, 0},
    };
    for (const Rec& rec : recs) {
        u8(rec.op);
        u8(rec.side);
        u8(rec.tif);
        u8(0);
        u64(rec.seq);
        u64(rec.id);
        u64(static_cast<std::uint64_t>(rec.px));
        u64(rec.qty);
    }
    out.close();
    const ReplayResult binary = replayFile(bin, config, false);
    ASSERT_TRUE(binary.ok()) << binary.error;
    EXPECT_EQ(binary.sha256, a.sha256);
    EXPECT_EQ(binary.commands, a.commands);
}
