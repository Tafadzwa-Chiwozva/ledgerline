#include "ledgerline/gateway_server.hpp"

#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

#include "ledgerline.grpc.pb.h"

namespace ledgerline {
namespace {

ledgerline::v1::ReportEvent toProto(const GatewayEvent& event) {
    ledgerline::v1::ReportEvent out;
    out.set_kind(static_cast<ledgerline::v1::ReportKind>(event.kind));
    out.set_reason(event.reason);
    out.set_side(event.side == 0 ? ledgerline::v1::SIDE_BUY : ledgerline::v1::SIDE_SELL);
    out.set_order_id(event.orderId);
    out.set_maker_id(event.makerId);
    out.set_taker_id(event.takerId);
    out.set_price(event.price);
    out.set_quantity(event.quantity);
    out.set_sequence(event.sequence);
    return out;
}

void fillReport(const GatewayResult& result, ledgerline::v1::OrderReport* out) {
    out->set_truncated(result.truncated != 0);
    out->set_bid_ok(result.bidOk != 0);
    out->set_best_bid(result.bestBid);
    out->set_ask_ok(result.askOk != 0);
    out->set_best_ask(result.bestAsk);
    out->set_live_orders(result.liveOrders);
    for (std::uint16_t i = 0; i < result.count; ++i) {
        *out->add_events() = toProto(result.events[i]);
    }
}

class Service final : public ledgerline::v1::OrderGateway::Service {
public:
    explicit Service(Gateway& gateway) : gateway_(gateway) {}

    grpc::Status Submit(grpc::ServerContext*, const ledgerline::v1::SubmitRequest* request,
                        ledgerline::v1::OrderReport* response) override {
        GatewayCommand command;
        command.op = GatewayCommand::Op::Submit;
        command.orderId = request->order_id();
        command.side = request->side() == ledgerline::v1::SIDE_SELL ? 1 : 0;
        command.price = request->price();
        command.quantity = request->quantity();
        command.market = request->market() ? 1 : 0;
        if (request->time_in_force() == ledgerline::v1::TIF_IOC) {
            command.tif = 1;
        } else if (request->time_in_force() == ledgerline::v1::TIF_FOK) {
            command.tif = 2;
        }
        const GatewayResult result = gateway_.roundTrip(command);
        if (result.rejected != 0) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "gateway is stopping");
        }
        fillReport(result, response);
        return grpc::Status::OK;
    }

    grpc::Status Cancel(grpc::ServerContext*, const ledgerline::v1::CancelRequest* request,
                        ledgerline::v1::OrderReport* response) override {
        GatewayCommand command;
        command.op = GatewayCommand::Op::Cancel;
        command.orderId = request->order_id();
        const GatewayResult result = gateway_.roundTrip(command);
        if (result.rejected != 0) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "gateway is stopping");
        }
        fillReport(result, response);
        return grpc::Status::OK;
    }

    grpc::Status Modify(grpc::ServerContext*, const ledgerline::v1::ModifyRequest* request,
                        ledgerline::v1::OrderReport* response) override {
        GatewayCommand command;
        command.op = GatewayCommand::Op::Modify;
        command.orderId = request->order_id();
        command.price = request->price();
        command.quantity = request->quantity();
        const GatewayResult result = gateway_.roundTrip(command);
        if (result.rejected != 0) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "gateway is stopping");
        }
        fillReport(result, response);
        return grpc::Status::OK;
    }

    grpc::Status Snapshot(grpc::ServerContext*, const ledgerline::v1::SnapshotRequest*,
                          ledgerline::v1::BookSnapshot* response) override {
        GatewayCommand command;
        command.op = GatewayCommand::Op::Snapshot;
        const GatewayResult result = gateway_.roundTrip(command);
        if (result.rejected != 0) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "gateway is stopping");
        }
        response->set_truncated(result.levelsTruncated != 0);
        response->set_bid_ok(result.bidOk != 0);
        response->set_best_bid(result.bestBid);
        response->set_ask_ok(result.askOk != 0);
        response->set_best_ask(result.bestAsk);
        response->set_live_orders(result.liveOrders);
        for (std::uint16_t i = 0; i < result.levelCount; ++i) {
            auto* level = response->add_levels();
            level->set_side(result.levels[i].side == 0 ? ledgerline::v1::SIDE_BUY
                                                       : ledgerline::v1::SIDE_SELL);
            level->set_price(result.levels[i].price);
            level->set_quantity(result.levels[i].quantity);
            level->set_order_id(result.levels[i].orderId);
        }
        return grpc::Status::OK;
    }

    grpc::Status Stream(grpc::ServerContext* context, const ledgerline::v1::StreamRequest*,
                        grpc::ServerWriter<ledgerline::v1::MarketEvent>* writer) override {
        if (!gateway_.acquireStream()) {
            return grpc::Status(grpc::StatusCode::ALREADY_EXISTS, "one stream consumer");
        }
        std::uint32_t idle = 0;
        while (!context->IsCancelled()) {
            StreamNote note;
            if (!gateway_.popStream(note)) {
                ++idle;
                if (idle < 64) {
#if defined(__x86_64__)
                    _mm_pause();
#else
                    std::this_thread::yield();
#endif
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
                continue;
            }
            idle = 0;
            ledgerline::v1::MarketEvent message;
            message.set_carries_event(note.hasEvent != 0);
            message.set_bid_ok(note.bidOk != 0);
            message.set_best_bid(note.bestBid);
            message.set_ask_ok(note.askOk != 0);
            message.set_best_ask(note.bestAsk);
            message.set_dropped(note.dropped);
            if (note.hasEvent != 0) {
                *message.mutable_event() = toProto(note.event);
            }
            if (!writer->Write(message)) {
                break;
            }
        }
        gateway_.releaseStream();
        return grpc::Status::OK;
    }

private:
    Gateway& gateway_;
};

}  // namespace

struct GatewayServer::Impl {
    explicit Impl(BookConfig config) : gateway(std::move(config)), service(gateway) {}
    Gateway gateway;
    Service service;
    std::unique_ptr<grpc::Server> server;
};

GatewayServer::GatewayServer(BookConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}

GatewayServer::~GatewayServer() {
    shutdown();
}

int GatewayServer::listen(const std::string& address) {
    impl_->gateway.start();
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort(address, grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(&impl_->service);
    impl_->server = builder.BuildAndStart();
    if (!impl_->server) {
        return 0;
    }
    return port;
}

void GatewayServer::shutdown() {
    if (impl_->server) {
        impl_->server->Shutdown();
        impl_->server->Wait();
        impl_->server.reset();
    }
    impl_->gateway.stop();
}

}  // namespace ledgerline
