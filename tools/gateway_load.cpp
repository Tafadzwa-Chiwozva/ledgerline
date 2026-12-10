#include "ledgerline.grpc.pb.h"
#include "ledgerline/hdr_histogram.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <sched.h>
#include <string>

#include <grpcpp/grpcpp.h>

namespace {

void usage() {
    std::cerr << "usage: ledgerline-load --target HOST:PORT [--orders N] [--warmup N]\n";
}

bool argValue(int argc, char** argv, int& i, const char* flag, std::string& out) {
    if (std::string(argv[i]) != flag) {
        return false;
    }
    if (i + 1 >= argc) {
        return false;
    }
    out = argv[++i];
    return true;
}

std::uint64_t nsNow() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

void printHist(const char* name, const ledgerline::HdrHistogram& hist) {
    std::cout << name << " samples " << hist.samples() << " p50_ns " << hist.valueAt(0.50)
              << " p99_ns " << hist.valueAt(0.99) << " p99_9_ns " << hist.valueAt(0.999)
              << " max_ns " << hist.maximum() << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    std::string target = "127.0.0.1:50051";
    int orders = 100000;
    int warmup = 2000;
    for (int i = 1; i < argc; ++i) {
        std::string value;
        if (argValue(argc, argv, i, "--target", value)) {
            target = value;
        } else if (argValue(argc, argv, i, "--orders", value)) {
            orders = std::stoi(value);
        } else if (argValue(argc, argv, i, "--warmup", value)) {
            warmup = std::stoi(value);
        } else if (std::string(argv[i]) == "--help") {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }
    if (orders <= 0) {
        usage();
        return 2;
    }

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(2, &set);
    if (sched_setaffinity(0, sizeof(set), &set) == 0) {
        std::cout << "affinity cpu2 ok\n";
    } else {
        std::cout << "affinity cpu2 errno " << errno << '\n';
    }

    auto channel = grpc::CreateChannel(target, grpc::InsecureChannelCredentials());
    auto stub = ledgerline::v1::OrderGateway::NewStub(channel);
    ledgerline::HdrHistogram submits;
    ledgerline::HdrHistogram cancels;
    int failures = 0;

    auto once = [&](bool record) {
        const auto id = static_cast<std::uint64_t>(record ? submits.samples() + 1 : 1);
        ledgerline::v1::SubmitRequest submit;
        submit.set_order_id(id);
        submit.set_side(ledgerline::v1::SIDE_BUY);
        submit.set_price(100);
        submit.set_quantity(1);
        submit.set_time_in_force(ledgerline::v1::TIF_GTC);
        ledgerline::v1::OrderReport report;
        grpc::ClientContext submitCtx;
        const std::uint64_t t0 = nsNow();
        const grpc::Status submitStatus = stub->Submit(&submitCtx, submit, &report);
        const std::uint64_t t1 = nsNow();
        if (!submitStatus.ok()) {
            ++failures;
            return;
        }
        ledgerline::v1::CancelRequest cancel;
        cancel.set_order_id(id);
        grpc::ClientContext cancelCtx;
        const std::uint64_t t2 = nsNow();
        const grpc::Status cancelStatus = stub->Cancel(&cancelCtx, cancel, &report);
        const std::uint64_t t3 = nsNow();
        if (!cancelStatus.ok()) {
            ++failures;
            return;
        }
        if (record) {
            submits.record(t1 - t0);
            cancels.record(t3 - t2);
        }
    };

    for (int i = 0; i < warmup; ++i) {
        once(false);
    }
    const std::uint64_t base = 1000;
    const std::uint64_t started = nsNow();
    for (int i = 0; i < orders; ++i) {
        const auto id = base + static_cast<std::uint64_t>(i) + 1;
        ledgerline::v1::SubmitRequest submit;
        submit.set_order_id(id);
        submit.set_side(ledgerline::v1::SIDE_BUY);
        submit.set_price(100);
        submit.set_quantity(1);
        submit.set_time_in_force(ledgerline::v1::TIF_GTC);
        ledgerline::v1::OrderReport report;
        grpc::ClientContext submitCtx;
        const std::uint64_t t0 = nsNow();
        const grpc::Status submitStatus = stub->Submit(&submitCtx, submit, &report);
        const std::uint64_t t1 = nsNow();
        if (!submitStatus.ok() || report.events_size() == 0 ||
            report.events(0).kind() == ledgerline::v1::REPORT_REJECT) {
            ++failures;
            continue;
        }
        ledgerline::v1::CancelRequest cancel;
        cancel.set_order_id(id);
        grpc::ClientContext cancelCtx;
        const std::uint64_t t2 = nsNow();
        const grpc::Status cancelStatus = stub->Cancel(&cancelCtx, cancel, &report);
        const std::uint64_t t3 = nsNow();
        if (!cancelStatus.ok()) {
            ++failures;
            continue;
        }
        submits.record(t1 - t0);
        cancels.record(t3 - t2);
    }
    const std::uint64_t elapsed = nsNow() - started;
    const double seconds = static_cast<double>(elapsed) / 1e9;
    const double rpcs = static_cast<double>(submits.samples() + cancels.samples());
    std::cout << "target " << target << '\n';
    std::cout << "orders " << orders << " warmup " << warmup << " failures " << failures << '\n';
    std::cout << "elapsed_ns " << elapsed << '\n';
    std::cout << "rpc_per_s " << (seconds > 0 ? rpcs / seconds : 0) << '\n';
    printHist("submit", submits);
    printHist("cancel", cancels);
    return failures == 0 && submits.samples() == static_cast<std::uint64_t>(orders) ? 0 : 1;
}
