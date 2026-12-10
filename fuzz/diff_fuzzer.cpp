#include "ledgerline/order_book.hpp"
#include "ledgerline/reference_book.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace {

using namespace ledgerline;

BookConfig fuzzCfg() {
    BookConfig config;
    config.minPrice = Price::fromRaw(0);
    config.tickCount = 48;
    config.maxOrders = 24;
    config.maxOrderId = 16;
    return config;
}

struct Rec {
    std::vector<Event> ev;
    bool overflow = false;
    Rec() { ev.reserve(64); }
    void on(const Event& event) noexcept {
        if (ev.size() == ev.capacity()) {
            overflow = true;
            return;
        }
        ev.push_back(event);
    }
};

struct Row {
    Side side{};
    Price price{};
    OrderId id = 0;
    Quantity qty = 0;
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

bool same(OrderBook& fast, ReferenceBook& ref, auto&& fn) {
    Rec a;
    Rec b;
    fn(fast, a);
    fn(ref, b);
    if (a.overflow || b.overflow || a.ev != b.ev) {
        return false;
    }
    return snap(fast) == snap(ref) && fast.volume() == ref.volume() &&
           fast.bestBid() == ref.bestBid() && fast.bestAsk() == ref.bestAsk() &&
           fast.audit() == AuditStatus::Ok && ref.audit() == AuditStatus::Ok &&
           fast.volume().conserved();
}

int runBytes(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }
    OrderBook fast(fuzzCfg());
    ReferenceBook ref(fuzzCfg());
    std::size_t i = 0;
    auto next = [&]() -> std::uint8_t {
        if (i >= size) {
            return 0;
        }
        return data[i++];
    };
    int ops = 0;
    while (i < size && ops < 4000) {
        const std::uint8_t op = next();
        const auto seq = static_cast<std::uint64_t>(ops + 1);
        const OrderId id = static_cast<OrderId>((next() % 16u) + 1u);
        const Side side = (next() & 1u) != 0 ? Side::Buy : Side::Ask;
        const Price price = Price::fromRaw(next() % 48u);
        const Quantity qty = static_cast<Quantity>((next() % 8u) + 1u);
        const int tifCode = next() % 3;
        const TimeInForce tif = tifCode == 0   ? TimeInForce::GTC
                                : tifCode == 1 ? TimeInForce::IOC
                                               : TimeInForce::FOK;
        bool ok = true;
        switch (op % 5) {
            case 0: {
                NewOrder order{seq, id, side, price, qty, OrderType::Limit, tif};
                ok = same(fast, ref, [&](auto& book, Rec& sink) { book.add(order, sink); });
                break;
            }
            case 1:
                ok = same(fast, ref, [&](auto& book, Rec& sink) {
                    book.cancel(CancelRequest{seq, id}, sink);
                });
                break;
            case 2:
                ok = same(fast, ref, [&](auto& book, Rec& sink) {
                    book.modify(ModifyRequest{seq, id, price, qty}, sink);
                });
                break;
            case 3:
                ok = same(fast, ref, [&](auto& book, Rec& sink) {
                    book.replace(ModifyRequest{seq, id, price, qty}, sink);
                });
                break;
            default: {
                NewOrder order{seq, id, side, price, qty, OrderType::Market, tif};
                ok = same(fast, ref, [&](auto& book, Rec& sink) { book.add(order, sink); });
                break;
            }
        }
        if (!ok) {
            std::abort();
        }
        ++ops;
    }
    return 0;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    return runBytes(data, size);
}

#ifndef LEDGERLINE_LIBFUZZER
#include <random>

int main() {
    std::mt19937_64 rng(23);
    std::uint8_t buf[2048];
    for (int trial = 0; trial < 50; ++trial) {
        for (unsigned char& byte : buf) {
            byte = static_cast<std::uint8_t>(rng());
        }
        runBytes(buf, sizeof(buf));
    }
    return 0;
}
#endif
