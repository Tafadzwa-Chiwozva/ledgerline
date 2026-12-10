#include "ledgerline/order_book.hpp"
#include "ledgerline/reference_book.hpp"

#include <cstdint>

#include <benchmark/benchmark.h>

using namespace ledgerline;

struct Nop {
    void on(const Event&) noexcept {}
};

BookConfig benchCfg() {
    BookConfig config;
    config.minPrice = Price::fromRaw(0);
    config.tickCount = 4096;
    config.maxOrders = 100000;
    config.maxOrderId = 200000;
    return config;
}

void BM_AddCancel(benchmark::State& state) {
    OrderBook book(benchCfg());
    Nop sink;
    OrderId id = 1;
    for (auto _ : state) {
        NewOrder order;
        order.sequence = id;
        order.id = id;
        order.side = Side::Buy;
        order.price = Price::fromRaw(1000 + static_cast<Price::RawType>(id % 64));
        order.quantity = 10;
        book.add(order, sink);
        book.cancel(CancelRequest{id, id}, sink);
        benchmark::DoNotOptimize(book.liveOrders());
        ++id;
        if (id > 150000) {
            id = 1;
        }
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()) * 2);
}

void BM_RefAddCancel(benchmark::State& state) {
    ReferenceBook book(benchCfg());
    Nop sink;
    OrderId id = 1;
    for (auto _ : state) {
        NewOrder order;
        order.sequence = id;
        order.id = id;
        order.side = Side::Buy;
        order.price = Price::fromRaw(1000 + static_cast<Price::RawType>(id % 64));
        order.quantity = 10;
        book.add(order, sink);
        book.cancel(CancelRequest{id, id}, sink);
        benchmark::DoNotOptimize(book.liveOrders());
        ++id;
        if (id > 150000) {
            id = 1;
        }
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()) * 2);
}

void BM_CrossOne(benchmark::State& state) {
    OrderBook book(benchCfg());
    Nop sink;
    NewOrder rest;
    rest.id = 1;
    rest.side = Side::Ask;
    rest.price = Price::fromRaw(500);
    rest.quantity = 1;
    rest.tif = TimeInForce::GTC;
    book.add(rest, sink);
    OrderId id = 2;
    for (auto _ : state) {
        NewOrder taker;
        taker.sequence = id;
        taker.id = id;
        taker.side = Side::Buy;
        taker.price = Price::fromRaw(500);
        taker.quantity = 1;
        taker.tif = TimeInForce::GTC;
        book.add(taker, sink);
        NewOrder maker;
        maker.sequence = id;
        maker.id = id + 1;
        maker.side = Side::Ask;
        maker.price = Price::fromRaw(500);
        maker.quantity = 1;
        book.add(maker, sink);
        benchmark::DoNotOptimize(book.liveOrders());
        id += 2;
        if (id > 150000) {
            state.PauseTiming();
            book = OrderBook(benchCfg());
            book.add(rest, sink);
            id = 2;
            state.ResumeTiming();
        }
    }
    state.SetItemsProcessed(static_cast<std::int64_t>(state.iterations()) * 2);
}

BENCHMARK(BM_AddCancel);
BENCHMARK(BM_RefAddCancel);
BENCHMARK(BM_CrossOne);
BENCHMARK_MAIN();
