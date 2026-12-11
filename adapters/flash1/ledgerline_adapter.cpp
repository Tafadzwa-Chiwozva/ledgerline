// Flash One matching-engine-benchmark adapter.
//
// Build:
//   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
//   cmake --build build --target ledgerline_flash1
//   ./harness --engine build/libledgerline_flash1.so --scenario normal --mode perf
//
// The book is sized in engine_init, outside the timed window. engine_prebuild
// then shrinks that window to the next power of two that covers the workload's
// prices (still empty, still untimed). engine_on_* does not allocate. Modify
// is cancel-and-reinsert (the harness contract), which is OrderBook::replace,
// not OrderBook::modify. engine_on_batch is intentionally not exported.

#include "ledgerline/order_book.hpp"
#include "ledgerline/reference_book.hpp"
#include "matching_engine_api.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace {

#if defined(LEDGERLINE_REFERENCE_BOOK)
using EngineBook = ledgerline::ReferenceBook;
#else
using EngineBook = ledgerline::OrderBook;
#endif

// LEDGERLINE_FLASH1_TICKS overrides the index width. Unset means 2^17, which
// covers the canonical seed-23 spans. Set it to 2000000 to measure the wide
// index against that default. Values outside [1024, 2^22] are ignored.
std::uint32_t windowFloor() {
    constexpr std::uint32_t kDefault = 131072;
    const char* env = std::getenv("LEDGERLINE_FLASH1_TICKS");
    if (env == nullptr || env[0] == '\0') {
        return kDefault;
    }
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end == env || *end != '\0' || parsed < 1024ul || parsed > (1ul << 22)) {
        return kDefault;
    }
    return static_cast<std::uint32_t>(parsed);
}

ledgerline::BookConfig defaultConfig() {
    ledgerline::BookConfig config;
    // Centred on the harness mid (33,504). The default 2^17 ticks covers the
    // canonical seed-23 spans, including flash-crash (about 27.5k..65.4k).
    // Peak resting book in those workloads is about 42k orders.
    const std::uint32_t ticks = windowFloor();
    config.minPrice = ledgerline::Price::fromRaw(33'504 - static_cast<std::int64_t>(ticks / 2u));
    config.tickCount = ticks;
    config.maxOrders = 250'000;
    config.maxOrderId = 2'000'000;
    return config;
}

struct State {
    const me_transport_t* transport = nullptr;
    void* sink = nullptr;
    std::unique_ptr<EngineBook> book;
    bool sawPrice = false;
    std::int64_t minPrice = 0;
    std::int64_t maxPrice = 0;
    std::uint32_t windowFloor = 131072;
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

// Called only from engine_prebuild, while the book is still empty. Grows by
// powers of two so a walking price range rebuilds a handful of times, not once
// per tick. A window that already covers the range and is within 2x of the
// target is left alone.
void adoptWindow() {
    if (!g.sawPrice) {
        return;
    }
    std::int64_t lo = g.minPrice;
    std::int64_t hi = g.maxPrice;
    constexpr std::int64_t kPad = 64;
    if (lo > std::numeric_limits<std::int64_t>::min() + kPad) {
        lo -= kPad;
    }
    if (hi < std::numeric_limits<std::int64_t>::max() - kPad) {
        hi += kPad;
    }
    if (hi < lo) {
        return;
    }
    const auto span = static_cast<std::uint64_t>(hi - lo) + 1ull;
    // 2^17 ticks covers every canonical seed-23 scenario (widest span is the
    // flash-crash, about 38k ticks) when the window is centred on the first
    // price. Anything wider doubles from here, so prebuild rebuilds once.
    std::uint32_t ticks = g.windowFloor;
    while (static_cast<std::uint64_t>(ticks) < span && ticks < (1u << 22)) {
        ticks <<= 1;
    }
    // Centre the observed range so the next prices, in either direction, stay
    // inside the window until the range has roughly doubled.
    const auto slack =
        static_cast<std::uint64_t>(ticks) > span ? static_cast<std::uint64_t>(ticks) - span : 0ull;
    std::int64_t origin = lo;
    if (slack / 2u > 0 &&
        origin > std::numeric_limits<std::int64_t>::min() + static_cast<std::int64_t>(slack / 2u)) {
        origin -= static_cast<std::int64_t>(slack / 2u);
    }
    if (g.book) {
        std::uint32_t index = 0;
        const ledgerline::BookConfig& current = g.book->config();
        const bool covers =
            ledgerline::priceToIndex(current, ledgerline::Price::fromRaw(g.minPrice), index) &&
            ledgerline::priceToIndex(current, ledgerline::Price::fromRaw(g.maxPrice), index);
        if (covers && current.tickCount <= ticks * 2u && current.tickCount * 2u >= ticks) {
            return;
        }
    }
    ledgerline::BookConfig config = g.book ? g.book->config() : defaultConfig();
    if (g.maxId > config.maxOrderId) {
        const auto grown = std::max(g.maxId, config.maxOrderId * 2u);
        config.maxOrderId = std::min<std::uint64_t>(grown, 16'000'000ull);
    }
    config.minPrice = ledgerline::Price::fromRaw(origin);
    config.tickCount = ticks;
    try {
        g.book = std::make_unique<EngineBook>(config);
    } catch (const std::exception&) {
        g.book.reset();
    }
}

void ensure() {
    // A failed prebuild leaves no book. Rebuild the default once. Never replace
    // a live book: that would drop resting state inside the timed window.
    if (g.book) {
        return;
    }
    try {
        g.book = std::make_unique<EngineBook>(defaultConfig());
    } catch (const std::exception&) {
        g.book.reset();
    }
}

}  // namespace

extern "C" {

void engine_init(uint64_t /*seed*/, const me_transport_t* transport, void* report_sink) {
    g = State{};
    g.transport = transport;
    g.sink = report_sink;
    g.windowFloor = windowFloor();
    try {
        g.book = std::make_unique<EngineBook>(defaultConfig());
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
    adoptWindow();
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
