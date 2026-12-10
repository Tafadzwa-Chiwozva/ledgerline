// Flash One matching-engine-benchmark adapter.
//
// Build:
//   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
//   cmake --build build --target ledgerline_flash1
//   ./harness --engine build/libledgerline_flash1.so --scenario normal --mode perf
//
// The book is sized in engine_init, outside the timed window. engine_prebuild
// only widens that sizing if a workload exceeds it. engine_on_* does not
// allocate. Modify is cancel-and-reinsert (the harness contract), which is
// OrderBook::replace, not OrderBook::modify. engine_on_batch is intentionally
// not exported: a native matcher should be timed one message at a time.

#include "ledgerline/order_book.hpp"
#include "matching_engine_api.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace {

ledgerline::BookConfig defaultConfig() {
    ledgerline::BookConfig config;
    config.minPrice = ledgerline::Price::fromRaw(0);
    // Covers the published equity workloads: mid near 33,504 ticks, flash-crash
    // spans of tens of thousands of ticks, peak resting book around 42k.
    config.tickCount = 2'000'000;
    config.maxOrders = 250'000;
    config.maxOrderId = 2'000'000;
    return config;
}

struct State {
    const me_transport_t* transport = nullptr;
    void* sink = nullptr;
    std::unique_ptr<ledgerline::OrderBook> book;
    bool sawPrice = false;
    std::int64_t minPrice = 0;
    std::int64_t maxPrice = 0;
    std::uint64_t maxId = 1;
    enum class Cmd : std::uint8_t { New, Cancel, Modify } cmd = Cmd::New;
};

State g;

void cpuPause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#else
    /* nothing */
#endif
}

void pushReport(const me_report_t& report) noexcept {
    if (g.transport == nullptr || g.sink == nullptr || g.transport->push == nullptr) {
        return;
    }
    while (g.transport->push(g.sink, &report) == 0) {
        cpuPause();
    }
}

struct ReportSink {
    void on(const ledgerline::Event& event) noexcept {
        me_report_t report{};
        report.sequence_number = event.sequence;
        report.order_id = event.orderId;
        report.side = event.side == ledgerline::Side::Buy ? 0 : 1;
        report.price_ticks = event.price.raw();
        report.quantity = static_cast<std::uint32_t>(std::min<ledgerline::Quantity>(
            event.quantity, std::numeric_limits<std::uint32_t>::max()));
        switch (event.kind) {
            case ledgerline::EventKind::Ack:
                report.type = ME_ORDER_ACK;
                break;
            case ledgerline::EventKind::Trade:
                report.type = ME_TRADE;
                report.maker_order_id = event.makerId;
                report.taker_order_id = event.takerId;
                report.side = 0;
                break;
            case ledgerline::EventKind::Cancel:
                report.type = ME_CANCEL_ACK;
                break;
            case ledgerline::EventKind::Modify:
                report.type = ME_MODIFY_ACK;
                break;
            case ledgerline::EventKind::Reject:
                if (g.cmd == State::Cmd::Cancel) {
                    report.type = ME_CANCEL_REJECT;
                } else if (g.cmd == State::Cmd::Modify) {
                    report.type = ME_MODIFY_REJECT;
                } else {
                    return;
                }
                report.side = 0;
                report.price_ticks = 0;
                report.quantity = 0;
                break;
        }
        pushReport(report);
    }
};

void notePrice(std::int64_t price) {
    if (!g.sawPrice) {
        g.sawPrice = true;
        g.minPrice = price;
        g.maxPrice = price;
        return;
    }
    g.minPrice = std::min(g.minPrice, price);
    g.maxPrice = std::max(g.maxPrice, price);
}

bool fits(const ledgerline::BookConfig& config) {
    if (g.maxId > config.maxOrderId) {
        return false;
    }
    if (!g.sawPrice) {
        return true;
    }
    std::uint32_t index = 0;
    return ledgerline::priceToIndex(config, ledgerline::Price::fromRaw(g.minPrice), index) &&
           ledgerline::priceToIndex(config, ledgerline::Price::fromRaw(g.maxPrice), index);
}

void rebuild() {
    ledgerline::BookConfig config = g.book ? g.book->config() : defaultConfig();
    if (g.maxId > config.maxOrderId) {
        const auto grown = std::max(g.maxId, config.maxOrderId * 2u);
        config.maxOrderId = std::min<std::uint64_t>(grown, 16'000'000ull);
    }
    if (g.sawPrice) {
        std::int64_t lo = g.minPrice;
        std::int64_t hi = g.maxPrice;
        if (lo > std::numeric_limits<std::int64_t>::min() + 16) {
            lo -= 16;
        }
        if (hi < std::numeric_limits<std::int64_t>::max() - 16) {
            hi += 16;
        }
        const auto span = static_cast<std::uint64_t>(hi - lo) + 1u;
        if (span <= (1u << 22)) {
            config.minPrice = ledgerline::Price::fromRaw(lo);
            config.tickCount = static_cast<std::uint32_t>(span);
        }
    }
    try {
        g.book = std::make_unique<ledgerline::OrderBook>(config);
    } catch (const std::exception&) {
        g.book.reset();
    }
}

void ensure() {
    // Never rebuild a live book: that would drop resting state inside the
    // timed window. Prebuild is the only place that widens capacity.
    if (!g.book) {
        rebuild();
    }
}

}  // namespace

extern "C" {

void engine_init(uint64_t /*seed*/, const me_transport_t* transport, void* report_sink) {
    g = State{};
    g.transport = transport;
    g.sink = report_sink;
    try {
        g.book = std::make_unique<ledgerline::OrderBook>(defaultConfig());
    } catch (const std::exception&) {
        g.book.reset();
    }
}

void engine_shutdown(void) {
    g = State{};
}

void engine_flush(void) {}

void engine_prebuild(uint8_t msg_type, const void* msg) {
    if (msg == nullptr) {
        return;
    }
    if (msg_type == 0) {
        const auto* order = static_cast<const new_order_t*>(msg);
        notePrice(order->price_ticks);
        g.maxId = std::max(g.maxId, order->order_id);
    } else if (msg_type == 2) {
        const auto* modify = static_cast<const modify_t*>(msg);
        notePrice(modify->new_price_ticks);
        g.maxId = std::max(g.maxId, modify->order_id);
    } else if (msg_type == 1) {
        const auto* cancel = static_cast<const cancel_t*>(msg);
        g.maxId = std::max(g.maxId, cancel->order_id);
    }
    if (g.book && !fits(g.book->config())) {
        rebuild();
    }
}

void engine_on_new_order(const new_order_t* order) {
    if (order == nullptr) {
        return;
    }
    ensure();
    if (!g.book) {
        return;
    }
    g.cmd = State::Cmd::New;
    ledgerline::NewOrder native;
    native.sequence = order->sequence_number;
    native.id = order->order_id;
    native.side = order->side == 0 ? ledgerline::Side::Buy : ledgerline::Side::Ask;
    native.price = ledgerline::Price::fromRaw(order->price_ticks);
    native.quantity = order->quantity;
    native.type = ledgerline::OrderType::Limit;
    native.tif = order->ioc != 0 ? ledgerline::TimeInForce::IOC : ledgerline::TimeInForce::GTC;
    g.book->add(native, ReportSink{});
}

void engine_on_cancel(const cancel_t* cancel) {
    if (cancel == nullptr) {
        return;
    }
    ensure();
    if (!g.book) {
        return;
    }
    g.cmd = State::Cmd::Cancel;
    g.book->cancel(ledgerline::CancelRequest{cancel->sequence_number, cancel->order_id},
                   ReportSink{});
}

void engine_on_modify(const modify_t* modify) {
    if (modify == nullptr) {
        return;
    }
    ensure();
    if (!g.book) {
        return;
    }
    g.cmd = State::Cmd::Modify;
    ledgerline::ModifyRequest request;
    request.sequence = modify->sequence_number;
    request.id = modify->order_id;
    request.price = ledgerline::Price::fromRaw(modify->new_price_ticks);
    request.quantity = modify->new_quantity;
    g.book->replace(request, ReportSink{});
}

int64_t engine_query_best_bid(void) {
    if (!g.book) {
        return INT64_MIN;
    }
    const ledgerline::Quote quote = g.book->bestBid();
    return quote.valid ? quote.price.raw() : INT64_MIN;
}

int64_t engine_query_best_ask(void) {
    if (!g.book) {
        return INT64_MAX;
    }
    const ledgerline::Quote quote = g.book->bestAsk();
    return quote.valid ? quote.price.raw() : INT64_MAX;
}

uint64_t engine_query_depth_at(int64_t price_ticks, uint8_t side) {
    if (!g.book) {
        return 0;
    }
    const auto bookSide = side == 0 ? ledgerline::Side::Buy : ledgerline::Side::Ask;
    return g.book->depthAt(bookSide, ledgerline::Price::fromRaw(price_ticks));
}

}  // extern "C"
