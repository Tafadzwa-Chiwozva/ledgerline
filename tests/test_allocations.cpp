#include "ledgerline/order_book.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

#include <gtest/gtest.h>

namespace {

std::atomic<std::uint64_t> g_allocs{0};

}  // namespace

void* operator new(std::size_t n) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(n == 0 ? 1 : n)) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new(std::size_t n, const std::nothrow_t&) noexcept {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(n == 0 ? 1 : n);
}

void* operator new[](std::size_t n) {
    return ::operator new(n);
}

void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
    return ::operator new(n, std::nothrow);
}

void operator delete(void* p) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
    std::free(p);
}
void operator delete(void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}
void operator delete[](void* p) noexcept {
    std::free(p);
}
void operator delete[](void* p, std::size_t) noexcept {
    std::free(p);
}
void operator delete[](void* p, const std::nothrow_t&) noexcept {
    std::free(p);
}

void* operator new(std::size_t n, std::align_val_t alignment) {
    g_allocs.fetch_add(1, std::memory_order_relaxed);
    std::size_t align = static_cast<std::size_t>(alignment);
    if (align < sizeof(void*)) {
        align = sizeof(void*);
    }
    if (n == 0) {
        n = align;
    }
    if (n % align != 0) {
        n += align - (n % align);
    }
    void* p = nullptr;
    if (posix_memalign(&p, align, n) != 0) {
        throw std::bad_alloc();
    }
    return p;
}

void* operator new[](std::size_t n, std::align_val_t alignment) {
    return ::operator new(n, alignment);
}

void* operator new(std::size_t n, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(n, alignment);
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void* p, std::align_val_t) noexcept {
    std::free(p);
}
void operator delete(void* p, std::size_t, std::align_val_t) noexcept {
    std::free(p);
}
void operator delete[](void* p, std::align_val_t) noexcept {
    std::free(p);
}
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept {
    std::free(p);
}

namespace {

using namespace ledgerline;

struct Log {
    Event* data = nullptr;
    std::size_t cap = 0;
    std::size_t n = 0;
    void on(const Event& event) noexcept {
        if (n < cap) {
            data[n++] = event;
        }
    }
};

}  // namespace

TEST(Allocations, HotPathDoesNotAllocate) {
    BookConfig config;
    config.minPrice = Price::fromRaw(0);
    config.tickCount = 256;
    config.maxOrders = 128;
    config.maxOrderId = 256;
    OrderBook book(config);
    std::vector<Event> storage(256);
    Log log{storage.data(), storage.size(), 0};

    const std::uint64_t before = g_allocs.load(std::memory_order_relaxed);
    for (OrderId id = 1; id <= 40; ++id) {
        NewOrder order;
        order.sequence = id;
        order.id = id;
        order.side = (id % 2u) == 0 ? Side::Ask : Side::Buy;
        order.price = Price::fromRaw(static_cast<Price::RawType>(100 + (id % 7)));
        order.quantity = 5;
        order.tif = TimeInForce::GTC;
        book.add(order, log);
    }
    for (OrderId id = 1; id <= 20; ++id) {
        book.cancel(CancelRequest{1000 + id, id}, log);
    }
    for (OrderId id = 21; id <= 40; ++id) {
        const Price px = Price::fromRaw(static_cast<Price::RawType>(100 + (id % 5)));
        book.modify(ModifyRequest{2000 + id, id, px, 3}, log);
        book.replace(ModifyRequest{3000 + id, id, px, 4}, log);
    }
    NewOrder market;
    market.sequence = 9000;
    market.id = 41;
    market.side = Side::Buy;
    market.quantity = 8;
    market.type = OrderType::Market;
    market.tif = TimeInForce::IOC;
    book.add(market, log);
    NewOrder ioc = market;
    ioc.sequence = 9001;
    ioc.id = 42;
    ioc.type = OrderType::Limit;
    ioc.price = Price::fromRaw(120);
    ioc.tif = TimeInForce::IOC;
    ioc.quantity = 3;
    book.add(ioc, log);
    NewOrder fok = ioc;
    fok.sequence = 9002;
    fok.id = 43;
    fok.tif = TimeInForce::FOK;
    fok.quantity = 1000;
    book.add(fok, log);
    (void)book.bestBid();
    (void)book.bestAsk();
    (void)book.depthAt(Side::Buy, Price::fromRaw(100));
    (void)book.volume();
    (void)book.audit();
    Quantity resting = 0;
    book.visit([&](Side, Price, OrderId, Quantity qty) { resting += qty; });
    const std::uint64_t after = g_allocs.load(std::memory_order_relaxed);
    EXPECT_EQ(before, after);
    EXPECT_GT(resting + book.volume().executed + book.volume().pulled, 0u);
}
