#include "ledgerline/gateway.hpp"

#include <atomic>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

ledgerline::BookConfig testBook() {
    ledgerline::BookConfig config;
    config.minPrice = ledgerline::Price::fromRaw(0);
    config.tickCount = 1000;
    config.maxOrders = 256;
    config.maxOrderId = 10000;
    return config;
}

ledgerline::GatewayCommand submit(std::uint64_t id, int side, std::int64_t price,
                                  std::uint64_t qty) {
    ledgerline::GatewayCommand command;
    command.op = ledgerline::GatewayCommand::Op::Submit;
    command.orderId = id;
    command.side = static_cast<std::uint8_t>(side);
    command.price = price;
    command.quantity = qty;
    command.tif = 0;
    return command;
}

}  // namespace

TEST(GatewayEngine, RestModifyCrossAndUnknownCancel) {
    ledgerline::Gateway gateway(testBook());
    gateway.start();

    const auto rested = gateway.roundTrip(submit(1, 0, 100, 5));
    ASSERT_EQ(rested.rejected, 0);
    ASSERT_GE(rested.count, 1);
    EXPECT_EQ(rested.events[0].kind, 0);
    EXPECT_EQ(rested.liveOrders, 1u);
    EXPECT_EQ(rested.bidOk, 1);
    EXPECT_EQ(rested.bestBid, 100);

    ledgerline::GatewayCommand smaller;
    smaller.op = ledgerline::GatewayCommand::Op::Modify;
    smaller.orderId = 1;
    smaller.price = 100;
    smaller.quantity = 3;
    const auto modified = gateway.roundTrip(smaller);
    EXPECT_EQ(modified.rejected, 0);
    EXPECT_EQ(modified.liveOrders, 1u);

    ledgerline::GatewayCommand snap;
    snap.op = ledgerline::GatewayCommand::Op::Snapshot;
    const auto shot = gateway.roundTrip(snap);
    ASSERT_EQ(shot.levelCount, 1);
    EXPECT_EQ(shot.levels[0].quantity, 3u);
    EXPECT_EQ(shot.levels[0].orderId, 1u);

    const auto sold = gateway.roundTrip(submit(2, 1, 100, 3));
    bool traded = false;
    for (std::uint16_t i = 0; i < sold.count; ++i) {
        if (sold.events[i].kind == 1) {
            traded = true;
            EXPECT_EQ(sold.events[i].price, 100);
            EXPECT_EQ(sold.events[i].quantity, 3u);
        }
    }
    EXPECT_TRUE(traded);
    EXPECT_EQ(sold.liveOrders, 0u);

    ledgerline::GatewayCommand missing;
    missing.op = ledgerline::GatewayCommand::Op::Cancel;
    missing.orderId = 99;
    const auto rejected = gateway.roundTrip(missing);
    ASSERT_GE(rejected.count, 1);
    EXPECT_EQ(rejected.events[0].kind, 4);
}

TEST(GatewayEngine, TwoProducersStayOnOneWriter) {
    ledgerline::Gateway gateway(testBook());
    gateway.start();
    std::atomic<int> failures{0};
    auto worker = [&](std::uint64_t base) {
        for (std::uint64_t i = 0; i < 40; ++i) {
            const auto id = base + i;
            const auto added = gateway.roundTrip(submit(id, 0, 50, 1));
            if (added.rejected != 0 || added.count == 0 || added.events[0].kind != 0) {
                failures.fetch_add(1);
            }
            ledgerline::GatewayCommand cancel;
            cancel.op = ledgerline::GatewayCommand::Op::Cancel;
            cancel.orderId = id;
            const auto gone = gateway.roundTrip(cancel);
            if (gone.rejected != 0) {
                failures.fetch_add(1);
            }
        }
    };
    std::thread left(worker, 100);
    std::thread right(worker, 200);
    left.join();
    right.join();
    ledgerline::GatewayCommand snap;
    snap.op = ledgerline::GatewayCommand::Op::Snapshot;
    const auto shot = gateway.roundTrip(snap);
    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(shot.liveOrders, 0u);
    EXPECT_EQ(shot.levelCount, 0);
}
