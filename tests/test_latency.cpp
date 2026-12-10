#include "ledgerline/hdr_histogram.hpp"
#include "ledgerline/load_mix.hpp"
#include "ledgerline/order_book.hpp"
#include "ledgerline/reference_book.hpp"

#include <cstdint>

#include <gtest/gtest.h>

TEST(HdrHistogram, ExactValuesBelow256) {
    ledgerline::HdrHistogram hist;
    for (int i = 0; i < 1000; ++i) {
        hist.record(50);
    }
    EXPECT_EQ(hist.samples(), 1000u);
    EXPECT_EQ(hist.valueAt(0.50), 50u);
    EXPECT_EQ(hist.valueAt(0.99), 50u);
    EXPECT_EQ(hist.valueAt(0.9999), 50u);
    EXPECT_EQ(hist.maximum(), 50u);
}

TEST(HdrHistogram, PercentileReachesTheTail) {
    ledgerline::HdrHistogram hist;
    for (int i = 0; i < 100; ++i) {
        hist.record(10);
    }
    hist.record(1000);
    EXPECT_EQ(hist.samples(), 101u);
    EXPECT_EQ(hist.valueAt(0.50), 10u);
    // ceil(0.99 * 101) = 100, still inside the 10 ns samples.
    EXPECT_EQ(hist.valueAt(0.99), 10u);
    // ceil(0.9999 * 101) = 101, the single outlier. 1000 ns quantizes upward.
    const std::uint64_t tail = hist.valueAt(0.9999);
    EXPECT_GE(tail, 1000u);
    EXPECT_LE(tail, 1000u + 1000u / 128u + 8u);
    EXPECT_EQ(hist.maximum(), 1000u);
    EXPECT_GE(ledgerline::HdrHistogram::upper(ledgerline::HdrHistogram::bucket(1000)), 1000u);
    EXPECT_LE(ledgerline::HdrHistogram::lower(ledgerline::HdrHistogram::bucket(1000)), 1000u);
}

TEST(LoadMix, FastBookMatchesReference) {
    constexpr std::size_t kMessages = 8000;
    const ledgerline::MixStream stream = ledgerline::buildMix(23, kMessages, 8);
    const std::uint64_t maxId = kMessages + stream.prefill.size() + 8;
    const ledgerline::BookConfig config = ledgerline::mixConfig(true, maxId);

    ledgerline::OrderBook fast(config);
    ledgerline::ReferenceBook ref(config);
    ledgerline::CountSink fastSink;
    ledgerline::CountSink refSink;
    std::uint64_t seq = 1;
    auto step = [&](const ledgerline::MixCommand& command) {
        ledgerline::applyMix(fast, command, seq, fastSink);
        ledgerline::applyMix(ref, command, seq, refSink);
        ++seq;
    };
    for (const ledgerline::MixCommand& command : stream.prefill) {
        step(command);
    }
    for (const ledgerline::MixCommand& command : stream.measured) {
        step(command);
    }

    EXPECT_EQ(fast.liveOrders(), ref.liveOrders());
    EXPECT_EQ(fast.liveOrders(), stream.expectedLive);
    EXPECT_EQ(fast.audit(), ledgerline::AuditStatus::Ok);
    EXPECT_EQ(ref.audit(), ledgerline::AuditStatus::Ok);
    EXPECT_EQ(fast.volume(), ref.volume());
    const ledgerline::Quote fastBid = fast.bestBid();
    const ledgerline::Quote refBid = ref.bestBid();
    EXPECT_EQ(fastBid.valid, refBid.valid);
    if (fastBid.valid && refBid.valid) {
        EXPECT_EQ(fastBid.price, refBid.price);
    }
    const ledgerline::Quote fastAsk = fast.bestAsk();
    const ledgerline::Quote refAsk = ref.bestAsk();
    EXPECT_EQ(fastAsk.valid, refAsk.valid);
    if (fastAsk.valid && refAsk.valid) {
        EXPECT_EQ(fastAsk.price, refAsk.price);
    }
    EXPECT_GT(fastSink.events, 0u);
    EXPECT_EQ(fastSink.events, refSink.events);
}
