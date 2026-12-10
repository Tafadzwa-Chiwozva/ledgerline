#include "ledgerline.grpc.pb.h"
#include "ledgerline/gateway_server.hpp"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>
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

}  // namespace

TEST(GatewayGrpc, SubmitSnapshotAndStream) {
    ledgerline::GatewayServer server(testBook());
    const int port = server.listen("127.0.0.1:0");
    ASSERT_GT(port, 0);
    const std::string target = "127.0.0.1:" + std::to_string(port);
    auto channel = grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
    auto stub = ledgerline::v1::OrderGateway::NewStub(channel);

    std::atomic<bool> sawTrade{false};
    std::thread reader([&] {
        grpc::ClientContext context;
        context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(3));
        ledgerline::v1::StreamRequest request;
        auto stream = stub->Stream(&context, request);
        ledgerline::v1::MarketEvent event;
        while (stream->Read(&event)) {
            if (event.carries_event() && event.event().kind() == ledgerline::v1::REPORT_TRADE) {
                sawTrade.store(true);
                context.TryCancel();
                break;
            }
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        grpc::ClientContext context;
        ledgerline::v1::SubmitRequest request;
        request.set_order_id(7);
        request.set_side(ledgerline::v1::SIDE_BUY);
        request.set_price(100);
        request.set_quantity(2);
        ledgerline::v1::OrderReport report;
        ASSERT_TRUE(stub->Submit(&context, request, &report).ok());
        ASSERT_GE(report.events_size(), 1);
        EXPECT_EQ(report.events(0).kind(), ledgerline::v1::REPORT_ACK);
    }
    {
        grpc::ClientContext context;
        ledgerline::v1::SnapshotRequest request;
        ledgerline::v1::BookSnapshot shot;
        ASSERT_TRUE(stub->Snapshot(&context, request, &shot).ok());
        ASSERT_EQ(shot.levels_size(), 1);
        EXPECT_EQ(shot.levels(0).quantity(), 2u);
        EXPECT_EQ(shot.best_bid(), 100);
    }
    {
        grpc::ClientContext context;
        ledgerline::v1::SubmitRequest request;
        request.set_order_id(8);
        request.set_side(ledgerline::v1::SIDE_SELL);
        request.set_price(100);
        request.set_quantity(2);
        ledgerline::v1::OrderReport report;
        ASSERT_TRUE(stub->Submit(&context, request, &report).ok());
    }
    reader.join();
    EXPECT_TRUE(sawTrade.load());
}
