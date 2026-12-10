#include "ledgerline/backtest.hpp"
#include "ledgerline/feed_log.hpp"
#include "ledgerline/scaled_decimal.hpp"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr std::int64_t kQty = 10'000;

std::string l2(int seq, const char* type, const std::string& updates) {
    return std::string("{\"channel\":\"l2_data\",\"sequence_num\":") + std::to_string(seq) +
           ",\"events\":[{\"type\":\"" + type + "\",\"product_id\":\"BTC-USD\",\"updates\":[" +
           updates + "]}]}";
}

std::string level(const char* side, const char* price, const char* qty) {
    return std::string("{\"side\":\"") + side + "\",\"price_level\":\"" + price +
           "\",\"new_quantity\":\"" + qty + "\"}";
}

bool writeLog(const std::string& path,
              const std::vector<std::pair<std::uint64_t, std::string>>& rows) {
    ledgerline::FeedLogWriter writer;
    if (!writer.open(path)) {
        return false;
    }
    for (const auto& row : rows) {
        if (!writer.write(row.first, row.second.data(),
                          static_cast<std::uint32_t>(row.second.size()))) {
            writer.close();
            return false;
        }
    }
    writer.close();
    return true;
}

ledgerline::BacktestConfig cfg() {
    ledgerline::BacktestConfig config;
    config.orderQty = kQty;
    config.levels = 1;
    config.latencyNs = 0;
    config.takeMilli = 200;
    config.makeMilli = 100;
    config.makerBps = 50;
    config.takerBps = 90;
    return config;
}

}  // namespace

TEST(BacktestFees, CeilAwayFromZero) {
    EXPECT_EQ(ledgerline::feeAtoms(1'010'000, 90), 9090);
    EXPECT_EQ(ledgerline::feeAtoms(1, 90), 1);
    EXPECT_EQ(ledgerline::feeAtoms(0, 90), 0);
    EXPECT_EQ(ledgerline::feeAtoms(1'000'000, 50), 5000);
    EXPECT_EQ(ledgerline::feeAtoms(-1, 90), 0);
    EXPECT_EQ(ledgerline::feeAtomsPpm(1'010'000, 9000), 9090);
    EXPECT_EQ(ledgerline::feeAtomsPpm(1, 9000), ledgerline::feeAtoms(1, 90));
    EXPECT_EQ(ledgerline::feeAtomsPpm(1'000'000, 225), 225);
    EXPECT_EQ(ledgerline::feeAtomsPpm(1, 225), 1);
    EXPECT_EQ(ledgerline::feeAtomsPpm(3, 0), 0);
}

TEST(BacktestFees, TakerBuyLosesTheHalfSpreadAndTheFee) {
    const std::string path = "bt-taker.llf3";
    ASSERT_TRUE(writeLog(
        path,
        {{0, l2(0, "snapshot", level("bid", "100", "2") + "," + level("offer", "101", "1"))}}));
    auto config = cfg();
    const auto stats = ledgerline::runBacktest(path, config);
    ASSERT_TRUE(stats.ok) << stats.reason;
    ASSERT_EQ(stats.fills, 1);
    EXPECT_FALSE(stats.events[0].maker);
    EXPECT_EQ(stats.events[0].price, 101 * ledgerline::kDecimalScale);
    EXPECT_EQ(stats.events[0].fee, 9090);
    EXPECT_EQ(stats.pnl, -14090);
    EXPECT_EQ(stats.fees, 9090);
    const auto again = ledgerline::runBacktest(path, config);
    EXPECT_EQ(again.digest, stats.digest);
    EXPECT_EQ(stats.digest.size(), 64u);
}

TEST(BacktestLatency, FillUsesTheBookAtArrival) {
    const std::string path = "bt-latency.llf3";
    const std::string moved = level("offer", "101", "0") + "," + level("offer", "103", "1");
    ASSERT_TRUE(writeLog(
        path, {{0, l2(0, "snapshot", level("bid", "100", "2") + "," + level("offer", "101", "1"))},
               {1'000'000'000ull, l2(1, "update", moved)}}));
    auto config = cfg();
    config.latencyNs = 1'000'000'000ull;
    const auto stats = ledgerline::runBacktest(path, config);
    ASSERT_TRUE(stats.ok) << stats.reason;
    int arrived = 0;
    for (const auto& event : stats.events) {
        if (event.arrivalNs <= 1'000'000'000ull) {
            ++arrived;
            EXPECT_EQ(event.decisionNs, 0u);
            EXPECT_EQ(event.arrivalNs, 1'000'000'000ull);
            EXPECT_EQ(event.price, 103 * ledgerline::kDecimalScale);
            EXPECT_EQ(event.fee, 9270);
        }
    }
    EXPECT_EQ(arrived, 1);
}

TEST(BacktestLatency, LaterBookDoesNotChangeAnEarlierFill) {
    const std::string prefix =
        l2(0, "snapshot", level("bid", "100", "2") + "," + level("offer", "101", "1"));
    const std::string atArrival =
        l2(1, "update", level("offer", "101", "0") + "," + level("offer", "103", "1"));
    const std::string cheap =
        l2(2, "update", level("offer", "103", "0") + "," + level("offer", "50", "1"));
    const std::string rich =
        l2(2, "update", level("offer", "103", "0") + "," + level("offer", "500", "1"));
    ASSERT_TRUE(writeLog("bt-div-a.llf3",
                         {{0, prefix}, {1'000'000'000ull, atArrival}, {2'000'000'000ull, cheap}}));
    ASSERT_TRUE(writeLog("bt-div-b.llf3",
                         {{0, prefix}, {1'000'000'000ull, atArrival}, {2'000'000'000ull, rich}}));
    auto config = cfg();
    config.latencyNs = 1'000'000'000ull;
    const auto a = ledgerline::runBacktest("bt-div-a.llf3", config);
    const auto b = ledgerline::runBacktest("bt-div-b.llf3", config);
    ASSERT_TRUE(a.ok) << a.reason;
    ASSERT_TRUE(b.ok) << b.reason;
    std::vector<ledgerline::FillEvent> earlyA;
    std::vector<ledgerline::FillEvent> earlyB;
    for (const auto& event : a.events) {
        if (event.arrivalNs <= 1'000'000'000ull) {
            earlyA.push_back(event);
        }
    }
    for (const auto& event : b.events) {
        if (event.arrivalNs <= 1'000'000'000ull) {
            earlyB.push_back(event);
        }
    }
    ASSERT_EQ(earlyA.size(), earlyB.size());
    ASSERT_EQ(earlyA.size(), 1u);
    EXPECT_EQ(earlyA[0].price, earlyB[0].price);
    EXPECT_EQ(earlyA[0].price, 103 * ledgerline::kDecimalScale);
    EXPECT_EQ(earlyA[0].fee, earlyB[0].fee);
    EXPECT_EQ(earlyA[0].arrivalNs, earlyB[0].arrivalNs);
}

TEST(BacktestQueue, PartialDepletionDoesNotFill) {
    const std::string path = "bt-queue-rest.llf3";
    ASSERT_TRUE(writeLog(
        path, {{0, l2(0, "snapshot", level("bid", "100", "5") + "," + level("offer", "101", "5"))},
               {1'000'000'000ull, l2(1, "update", level("bid", "100", "10"))},
               {1'100'000'000ull, l2(2, "update", level("bid", "100", "8"))},
               {1'200'000'000ull, l2(3, "update", level("bid", "100", "7"))}}));
    auto config = cfg();
    config.latencyNs = 200'000'000ull;
    config.takeMilli = 400;
    config.makeMilli = 100;
    const auto stats = ledgerline::runBacktest(path, config);
    ASSERT_TRUE(stats.ok) << stats.reason;
    EXPECT_EQ(stats.fills, 0);
}

TEST(BacktestQueue, ThroughFillsTheRestingOrder) {
    const std::string path = "bt-queue-through.llf3";
    const std::string through = level("bid", "100", "0") + "," + level("bid", "99", "7");
    ASSERT_TRUE(writeLog(
        path, {{0, l2(0, "snapshot", level("bid", "100", "5") + "," + level("offer", "101", "5"))},
               {1'000'000'000ull, l2(1, "update", level("bid", "100", "10"))},
               {1'100'000'000ull, l2(2, "update", level("bid", "100", "8"))},
               {1'200'000'000ull, l2(3, "update", level("bid", "100", "7"))},
               {1'300'000'000ull, l2(4, "update", through)}}));
    auto config = cfg();
    config.latencyNs = 200'000'000ull;
    config.takeMilli = 400;
    config.makeMilli = 100;
    const auto first = ledgerline::runBacktest(path, config);
    const auto second = ledgerline::runBacktest(path, config);
    ASSERT_TRUE(first.ok) << first.reason;
    ASSERT_EQ(first.fills, 1);
    EXPECT_TRUE(first.events[0].maker);
    EXPECT_TRUE(first.events[0].buy);
    EXPECT_EQ(first.events[0].price, 100 * ledgerline::kDecimalScale);
    EXPECT_EQ(first.events[0].fee, 5000);
    EXPECT_EQ(first.events[0].arrivalNs, 1'300'000'000ull);
    EXPECT_EQ(first.events[0].decisionNs, 1'000'000'000ull);
    EXPECT_EQ(second.digest, first.digest);

    config.decisionUntil = 1'300'000'000ull;
    const auto stopped = ledgerline::runBacktest(path, config);
    ASSERT_TRUE(stopped.ok) << stopped.reason;
    EXPECT_EQ(stopped.fills, 0);
}

TEST(BacktestInventory, CannotSellShortOrBuyAThirdClip) {
    const std::string sellPath = "bt-short.llf3";
    ASSERT_TRUE(writeLog(
        sellPath,
        {{0, l2(0, "snapshot", level("bid", "100", "1") + "," + level("offer", "101", "3"))},
         {1, l2(1, "update", level("offer", "101", "3"))}}));
    auto config = cfg();
    const auto sold = ledgerline::runBacktest(sellPath, config);
    ASSERT_TRUE(sold.ok) << sold.reason;
    EXPECT_EQ(sold.fills, 1);
    EXPECT_FALSE(sold.events[0].buy);
    EXPECT_EQ(sold.endBase, 0);

    const std::string buyPath = "bt-long.llf3";
    ASSERT_TRUE(writeLog(
        buyPath,
        {{0, l2(0, "snapshot", level("bid", "100", "3") + "," + level("offer", "101", "1"))},
         {1, l2(1, "update", level("bid", "100", "3"))}}));
    const auto bought = ledgerline::runBacktest(buyPath, config);
    ASSERT_TRUE(bought.ok) << bought.reason;
    EXPECT_EQ(bought.fills, 1);
    EXPECT_TRUE(bought.events[0].buy);
    EXPECT_EQ(bought.endBase, kQty * 2);
}

TEST(BacktestInventory, CashRunsOutWhenTheAskRunsAway) {
    const std::string path = "bt-cash.llf3";
    ASSERT_TRUE(writeLog(
        path, {{0, l2(0, "snapshot", level("bid", "100", "2") + "," + level("offer", "101", "1"))},
               {1'000'000'000ull,
                l2(1, "update", level("offer", "101", "0") + "," + level("offer", "400", "1"))}}));
    auto config = cfg();
    config.latencyNs = 1'000'000'000ull;
    const auto stats = ledgerline::runBacktest(path, config);
    ASSERT_TRUE(stats.ok) << stats.reason;
    EXPECT_EQ(stats.fills, 0);
    EXPECT_EQ(stats.endBase, kQty);
    EXPECT_EQ(stats.pnl, 0);
}

TEST(BacktestLookahead, SignalIsNotCalledAfterTheWindow) {
    const std::string path = "bt-window.llf3";
    ASSERT_TRUE(writeLog(
        path, {{0, l2(0, "snapshot", level("bid", "100", "1") + "," + level("offer", "101", "1"))},
               {400'000'000ull, l2(1, "update", level("bid", "100", "1"))},
               {900'000'000ull,
                l2(2, "update", level("offer", "101", "0") + "," + level("offer", "50", "1"))}}));
    auto config = cfg();
    config.decisionUntil = 500'000'000ull;
    std::uint64_t maxSeen = 0;
    bool sawFifty = false;
    const auto stats = ledgerline::runBacktest(
        path, config,
        [&](std::uint64_t now, const ledgerline::L2Book& book, std::int64_t, std::int64_t) {
            maxSeen = std::max(maxSeen, now);
            if (const auto ask = book.bestAsk()) {
                if (ask->price == 50 * ledgerline::kDecimalScale) {
                    sawFifty = true;
                }
            }
            return ledgerline::Intent::None;
        });
    ASSERT_TRUE(stats.ok) << stats.reason;
    EXPECT_LT(maxSeen, 500'000'000ull);
    EXPECT_FALSE(sawFifty);
    EXPECT_EQ(stats.fills, 0);
}

TEST(BacktestRoundTrip, ALosingCloseIsNotAWin) {
    const std::string path = "bt-round.llf3";
    ASSERT_TRUE(writeLog(
        path, {{0, l2(0, "snapshot", level("bid", "100", "3") + "," + level("offer", "101", "1"))},
               {1, l2(1, "update", level("bid", "100", "1") + "," + level("offer", "101", "5"))}}));
    const auto stats = ledgerline::runBacktest(path, cfg());
    ASSERT_TRUE(stats.ok) << stats.reason;
    EXPECT_EQ(stats.fills, 2);
    EXPECT_EQ(stats.closes, 1);
    EXPECT_EQ(stats.winningCloses, 0);
    EXPECT_LT(stats.pnl, 0);
}

TEST(BacktestTune, TiesKeepTheFirstThresholdAndHoldOutTheSecondHalf) {
    const std::string path = "bt-tune.llf3";
    ASSERT_TRUE(writeLog(
        path, {{0, l2(0, "snapshot", level("bid", "100", "1") + "," + level("offer", "101", "1"))},
               {40, l2(1, "update", level("bid", "100", "1.1"))},
               {60, l2(2, "update", level("bid", "100", "5"))},
               {100, l2(3, "update", level("bid", "100", "5"))}}));
    auto config = cfg();
    config.latencyNs = 0;
    const auto tuned = ledgerline::tuneObi(path, config);
    ASSERT_TRUE(tuned.ok) << tuned.reason;
    EXPECT_EQ(tuned.splitNs, 50u);
    EXPECT_EQ(tuned.takeMilli, 50);
    EXPECT_EQ(tuned.makeMilli, 25);
    EXPECT_EQ(tuned.trainPnl, 0);
    EXPECT_EQ(tuned.oos.fills, 1);
    EXPECT_LT(tuned.oos.pnl, 0);
    const auto again = ledgerline::tuneObi(path, config);
    EXPECT_EQ(again.oos.digest, tuned.oos.digest);
}

TEST(BacktestFixture, CommittedLogsMatchTheLockedDigest) {
    const std::string root = LEDGERLINE_SOURCE_DIR;
    const struct {
        const char* log;
        const char* digest;
    } files[] = {
        {"fixtures/coinbase/btc-usd-180s.llf3", "fixtures/coinbase/btc-usd-180s.backtest.sha256"},
        {"fixtures/coinbase/btc-usd-level2.llf3",
         "fixtures/coinbase/btc-usd-level2.backtest.sha256"},
    };
    for (const auto& file : files) {
        std::ifstream hex(root + "/" + file.digest);
        std::string expect;
        ASSERT_TRUE(hex >> expect) << file.digest;
        ledgerline::BacktestConfig config;
        config.latencyNs = 10'000'000ull;
        config.orderQty = kQty;
        config.levels = 1;
        const auto tuned = ledgerline::tuneObi(root + "/" + file.log, config);
        ASSERT_TRUE(tuned.ok) << file.log << " " << tuned.reason;
        EXPECT_EQ(tuned.oos.digest, expect) << file.log;
        const auto again = ledgerline::tuneObi(root + "/" + file.log, config);
        EXPECT_EQ(again.oos.digest, tuned.oos.digest);
    }
}

TEST(BacktestLogistic, TwoRunsMatch) {
    std::vector<std::pair<std::uint64_t, std::string>> rows;
    rows.push_back(
        {0, l2(0, "snapshot", level("bid", "100", "2") + "," + level("offer", "101", "1"))});
    for (int i = 1; i < 60; ++i) {
        const std::string qty = (i % 2 == 0) ? "3" : "1.5";
        const auto stamp = static_cast<std::uint64_t>(i) * static_cast<std::uint64_t>(1000000000);
        rows.push_back({stamp, l2(i, "update", level("bid", "100", qty.c_str()))});
    }
    ASSERT_TRUE(writeLog("bt-logit.llf3", rows));
    auto config = cfg();
    config.latencyNs = 0;
    const auto first = ledgerline::tuneLogistic("bt-logit.llf3", config);
    const auto second = ledgerline::tuneLogistic("bt-logit.llf3", config);
    ASSERT_TRUE(first.ok) << first.reason;
    ASSERT_TRUE(second.ok) << second.reason;
    EXPECT_EQ(first.oos.digest, second.oos.digest);
    EXPECT_EQ(first.oos.digest.size(), 64u);
}
