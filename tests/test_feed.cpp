#include "ledgerline/feed_controller.hpp"
#include "ledgerline/feed_log.hpp"
#include "ledgerline/feed_parse.hpp"
#include "ledgerline/l2_book.hpp"
#include "ledgerline/scaled_decimal.hpp"
#include "ledgerline/spsc_ring.hpp"

#include <atomic>
#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

ledgerline::ParsedEnvelope parse(std::string_view json) {
    ledgerline::FeedParser parser;
    return parser.parse(json.data(), json.size());
}

std::string snapshot(int seq) {
    return std::string("{\"channel\":\"l2_data\",\"sequence_num\":") + std::to_string(seq) +
           ",\"events\":[{\"type\":\"snapshot\",\"product_id\":\"BTC-USD\",\"updates\":["
           "{\"side\":\"bid\",\"price_level\":\"100.00\",\"new_quantity\":\"1.50\"},"
           "{\"side\":\"offer\",\"price_level\":\"101.00\",\"new_quantity\":\"2.00\"}]}]}";
}

std::string updateQty(int seq, const char* qty) {
    return std::string("{\"channel\":\"l2_data\",\"sequence_num\":") + std::to_string(seq) +
           ",\"events\":[{\"type\":\"update\",\"product_id\":\"BTC-USD\",\"updates\":["
           "{\"side\":\"bid\",\"price_level\":\"100.00\",\"new_quantity\":\"" +
           qty + "\"}]}]}";
}

std::string heartbeat(int seq) {
    return std::string("{\"channel\":\"heartbeats\",\"sequence_num\":") + std::to_string(seq) +
           ",\"events\":[{\"heartbeat_counter\":1}]}";
}

}  // namespace

TEST(ScaledDecimal, ParsesCoinbaseStrings) {
    std::int64_t value = 0;
    ASSERT_TRUE(ledgerline::parseScaled("21921.73", value));
    EXPECT_EQ(value, 2192173000000LL);
    ASSERT_TRUE(ledgerline::parseScaled("0.06317902", value));
    EXPECT_EQ(value, 6317902);
    ASSERT_TRUE(ledgerline::parseScaled("0", value));
    EXPECT_EQ(value, 0);
    EXPECT_FALSE(ledgerline::parseScaled("1.000000001", value));
    EXPECT_EQ(ledgerline::formatScaled(150000000), "1.5");
}

TEST(L2Book, RemoveAndCross) {
    ledgerline::L2Book book;
    book.setLevel(true, 100, 5);
    book.setLevel(false, 101, 7);
    EXPECT_FALSE(book.crossed());
    book.setLevel(true, 100, 0);
    EXPECT_FALSE(book.bestBid().has_value());
    book.setLevel(true, 102, 1);
    EXPECT_TRUE(book.crossed());
}

TEST(FeedController, HeartbeatAdvancesTheSharedSequence) {
    ledgerline::FeedController controller("BTC-USD");
    EXPECT_TRUE(controller.onEnvelope(parse(snapshot(1))).applied);
    EXPECT_TRUE(controller.live());
    auto beat = controller.onEnvelope(parse(heartbeat(2)));
    EXPECT_EQ(beat.anomaly, ledgerline::FeedAnomaly::None);
    EXPECT_TRUE(beat.live);
    auto changed = controller.onEnvelope(parse(updateQty(3, "1.25")));
    EXPECT_TRUE(changed.applied);
    EXPECT_EQ(controller.book().qtyAt(true, 10000000000LL), 125000000);
    EXPECT_EQ(controller.stats().heartbeats, 1u);
    EXPECT_EQ(controller.stats().gaps, 0u);
}

TEST(FeedController, DroppedMessageResyncsAndSnapshotRestores) {
    ledgerline::FeedController controller("BTC-USD");
    ASSERT_TRUE(controller.onEnvelope(parse(snapshot(1))).applied);
    ASSERT_TRUE(controller.onEnvelope(parse(updateQty(2, "1.25"))).applied);
    const auto before = controller.book().qtyAt(true, 10000000000LL);
    auto gap = controller.onEnvelope(parse(updateQty(4, "9.00")));
    EXPECT_EQ(gap.anomaly, ledgerline::FeedAnomaly::Gap);
    EXPECT_TRUE(gap.resubscribe);
    EXPECT_FALSE(gap.live);
    EXPECT_FALSE(controller.live());
    EXPECT_EQ(controller.book().bidLevels(), 0u);
    EXPECT_EQ(before, 125000000);
    auto ignored = controller.onEnvelope(parse(updateQty(5, "8.00")));
    EXPECT_FALSE(ignored.applied);
    EXPECT_FALSE(ignored.resubscribe);
    EXPECT_EQ(controller.stats().ignoredWhileStale, 1u);
    auto restored = controller.onEnvelope(parse(snapshot(6)));
    EXPECT_TRUE(restored.applied);
    EXPECT_TRUE(controller.live());
    EXPECT_FALSE(controller.book().crossed());
    EXPECT_EQ(controller.book().qtyAt(true, 10000000000LL), 150000000);
    EXPECT_EQ(controller.book().qtyAt(false, 10100000000LL), 200000000);
    EXPECT_EQ(controller.stats().resyncs, 1u);
}

TEST(FeedController, DuplicateAndReorderDoNotChangeTheBook) {
    ledgerline::FeedController controller("BTC-USD");
    ASSERT_TRUE(controller.onEnvelope(parse(snapshot(1))).applied);
    ASSERT_TRUE(controller.onEnvelope(parse(updateQty(2, "1.25"))).applied);
    auto dup = controller.onEnvelope(parse(updateQty(2, "9.00")));
    EXPECT_EQ(dup.anomaly, ledgerline::FeedAnomaly::Duplicate);
    EXPECT_TRUE(dup.live);
    EXPECT_FALSE(dup.resubscribe);
    EXPECT_EQ(controller.book().qtyAt(true, 10000000000LL), 125000000);
    auto old = controller.onEnvelope(parse(updateQty(1, "9.00")));
    EXPECT_EQ(old.anomaly, ledgerline::FeedAnomaly::OutOfOrder);
    EXPECT_TRUE(controller.live());
    EXPECT_EQ(controller.book().qtyAt(true, 10000000000LL), 125000000);
    auto next = controller.onEnvelope(parse(updateQty(3, "0")));
    EXPECT_TRUE(next.applied);
    EXPECT_EQ(controller.book().qtyAt(true, 10000000000LL), 0);
}

TEST(FeedController, MalformedAndDisconnectRecover) {
    ledgerline::FeedController controller("BTC-USD");
    ASSERT_TRUE(controller.onEnvelope(parse(snapshot(1))).applied);
    auto bad = controller.onEnvelope(parse("{"));
    EXPECT_EQ(bad.anomaly, ledgerline::FeedAnomaly::Malformed);
    EXPECT_TRUE(bad.resubscribe);
    EXPECT_FALSE(controller.live());
    controller.onDisconnect();
    EXPECT_FALSE(controller.hasSequence());
    auto again = controller.onEnvelope(parse(snapshot(0)));
    EXPECT_TRUE(again.applied);
    EXPECT_TRUE(controller.live());
    EXPECT_EQ(controller.stats().disconnects, 1u);
}

TEST(FeedController, CrossedUpdateClearsTheBook) {
    ledgerline::FeedController controller("BTC-USD");
    ASSERT_TRUE(controller.onEnvelope(parse(snapshot(1))).applied);
    const char* cross =
        "{\"channel\":\"l2_data\",\"sequence_num\":2,\"events\":[{\"type\":\"update\","
        "\"product_id\":\"BTC-USD\",\"updates\":["
        "{\"side\":\"bid\",\"price_level\":\"102\",\"new_quantity\":\"1\"}]}]}";
    auto decision = controller.onEnvelope(parse(cross));
    EXPECT_EQ(decision.anomaly, ledgerline::FeedAnomaly::Crossed);
    EXPECT_TRUE(decision.resubscribe);
    EXPECT_FALSE(controller.live());
    EXPECT_EQ(controller.book().bidLevels(), 0u);
    EXPECT_EQ(controller.book().askLevels(), 0u);
}

TEST(FeedController, SnapshotThatJumpsSequenceIsTheRecovery) {
    ledgerline::FeedController controller("BTC-USD");
    ASSERT_TRUE(controller.onEnvelope(parse(snapshot(1))).applied);
    auto jumped = controller.onEnvelope(parse(snapshot(4)));
    EXPECT_TRUE(jumped.applied);
    EXPECT_TRUE(controller.live());
    EXPECT_FALSE(jumped.resubscribe);
    EXPECT_EQ(controller.stats().gaps, 1u);
    EXPECT_EQ(controller.stats().resyncs, 0u);
    EXPECT_EQ(controller.stats().snapshots, 2u);
    EXPECT_FALSE(controller.book().crossed());
    auto next = controller.onEnvelope(parse(updateQty(5, "1.25")));
    EXPECT_TRUE(next.applied);
    EXPECT_EQ(controller.stats().gaps, 1u);
}

TEST(FeedController, AskIsAnAliasForOffer) {
    const char* json =
        "{\"channel\":\"l2_data\",\"sequence_num\":1,\"events\":[{\"type\":\"snapshot\","
        "\"product_id\":\"BTC-USD\",\"updates\":["
        "{\"side\":\"bid\",\"price_level\":\"100\",\"new_quantity\":\"1\"},"
        "{\"side\":\"ask\",\"price_level\":\"101\",\"new_quantity\":\"2\"}]}]}";
    ledgerline::FeedController controller("BTC-USD");
    auto decision = controller.onEnvelope(parse(json));
    EXPECT_TRUE(decision.applied);
    EXPECT_FALSE(controller.book().crossed());
    EXPECT_EQ(controller.book().qtyAt(false, 10100000000LL), 200000000);
}

TEST(FeedController, CrossedSnapshotIsRejected) {
    const char* json =
        "{\"channel\":\"l2_data\",\"sequence_num\":1,\"events\":[{\"type\":\"snapshot\","
        "\"product_id\":\"BTC-USD\",\"updates\":["
        "{\"side\":\"bid\",\"price_level\":\"105\",\"new_quantity\":\"1\"},"
        "{\"side\":\"offer\",\"price_level\":\"100\",\"new_quantity\":\"1\"}]}]}";
    ledgerline::FeedController controller("BTC-USD");
    auto decision = controller.onEnvelope(parse(json));
    EXPECT_EQ(decision.anomaly, ledgerline::FeedAnomaly::Crossed);
    EXPECT_FALSE(controller.live());
    EXPECT_TRUE(decision.resubscribe);
}

TEST(FeedLog, ReplayHashAndGap) {
    const std::string path = "feed-test-clean.llf3";
    ledgerline::FeedLogWriter writer;
    ASSERT_TRUE(writer.open(path));
    const std::string first = snapshot(1);
    const std::string beat = heartbeat(2);
    const std::string second = updateQty(3, "1.25");
    ASSERT_TRUE(writer.write(10, first.data(), static_cast<std::uint32_t>(first.size())));
    ASSERT_TRUE(writer.write(20, beat.data(), static_cast<std::uint32_t>(beat.size())));
    ASSERT_TRUE(writer.write(30, second.data(), static_cast<std::uint32_t>(second.size())));
    writer.close();
    const auto ok = ledgerline::replayFeedLog(path, "BTC-USD");
    EXPECT_TRUE(ok.ok) << ok.reason;
    EXPECT_TRUE(ok.live);
    EXPECT_EQ(ok.stats.heartbeats, 1u);
    EXPECT_EQ(ok.stats.gaps, 0u);
    EXPECT_EQ(ok.digest.size(), 64u);

    const std::string gapped = "feed-test-gap.llf3";
    ledgerline::FeedLogWriter gapWriter;
    ASSERT_TRUE(gapWriter.open(gapped));
    const std::string jump = updateQty(3, "1.00");
    ASSERT_TRUE(gapWriter.write(10, first.data(), static_cast<std::uint32_t>(first.size())));
    ASSERT_TRUE(gapWriter.write(20, jump.data(), static_cast<std::uint32_t>(jump.size())));
    gapWriter.close();
    const auto bad = ledgerline::replayFeedLog(gapped, "BTC-USD");
    EXPECT_FALSE(bad.ok);
}

// Offline. The file is a real BTC-USD capture, cut on a record boundary.
// CI does not open a socket.
TEST(FeedLog, RecordedCoinbaseFixtureReplays) {
    const std::string root = LEDGERLINE_SOURCE_DIR;
    const std::string path = root + "/fixtures/coinbase/btc-usd-level2.llf3";
    std::ifstream hex(root + "/fixtures/coinbase/btc-usd-level2.sha256");
    std::string expect;
    ASSERT_TRUE(hex >> expect);
    const auto result = ledgerline::replayFeedLog(path, "BTC-USD");
    EXPECT_TRUE(result.ok) << result.reason;
    EXPECT_TRUE(result.live);
    EXPECT_EQ(result.stats.gaps, 0u);
    EXPECT_EQ(result.stats.snapshots, 1u);
    EXPECT_GT(result.stats.appliedUpdates, 0u);
    EXPECT_GT(result.stats.heartbeats, 0u);
    EXPECT_EQ(result.digest, expect);
    const auto again = ledgerline::replayFeedLog(path, "BTC-USD");
    EXPECT_EQ(again.digest, result.digest);
}

TEST(SpscRing, FullThenDrain) {
    ledgerline::SpscRing<int, 2> ring;
    EXPECT_TRUE(ring.tryPush(1));
    EXPECT_TRUE(ring.tryPush(2));
    EXPECT_FALSE(ring.tryPush(3));
    int value = 0;
    ASSERT_TRUE(ring.tryPop(value));
    EXPECT_EQ(value, 1);
    EXPECT_TRUE(ring.tryPush(3));
    ASSERT_TRUE(ring.tryPop(value));
    EXPECT_EQ(value, 2);
    ASSERT_TRUE(ring.tryPop(value));
    EXPECT_EQ(value, 3);
    EXPECT_FALSE(ring.tryPop(value));
}

TEST(SpscRing, StressPreservesOrder) {
    constexpr std::uint64_t kCount = 200000;
    ledgerline::SpscRing<std::uint64_t, 1024> ring;
    std::atomic<bool> mismatch{false};
    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (!ring.tryPush(i)) {
                std::this_thread::yield();
            }
        }
    });
    for (std::uint64_t expect = 0; expect < kCount;) {
        std::uint64_t value = 0;
        if (!ring.tryPop(value)) {
            std::this_thread::yield();
            continue;
        }
        if (value != expect) {
            mismatch.store(true);
        }
        ++expect;
    }
    producer.join();
    EXPECT_FALSE(mismatch.load());
}
