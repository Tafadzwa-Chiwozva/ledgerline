#include "ledgerline/gateway_server.hpp"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>

namespace {

void usage() {
    std::cerr << "usage: ledgerline-gateway [--listen HOST:PORT] [--min-price N]\n"
                 "                          [--ticks N] [--max-orders N] [--max-id N]\n";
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

}  // namespace

int main(int argc, char** argv) {
    std::string listen = "0.0.0.0:50051";
    ledgerline::BookConfig config;
    config.minPrice = ledgerline::Price::fromRaw(0);
    config.tickCount = 100000;
    config.maxOrders = 65536;
    config.maxOrderId = 2000000;

    for (int i = 1; i < argc; ++i) {
        std::string value;
        if (argValue(argc, argv, i, "--listen", value)) {
            listen = value;
        } else if (argValue(argc, argv, i, "--min-price", value)) {
            config.minPrice = ledgerline::Price::fromRaw(std::stoll(value));
        } else if (argValue(argc, argv, i, "--ticks", value)) {
            config.tickCount = static_cast<std::uint32_t>(std::stoul(value));
        } else if (argValue(argc, argv, i, "--max-orders", value)) {
            config.maxOrders = static_cast<std::uint32_t>(std::stoul(value));
        } else if (argValue(argc, argv, i, "--max-id", value)) {
            config.maxOrderId = std::stoull(value);
        } else if (std::string(argv[i]) == "--help") {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }

    ledgerline::GatewayServer server(config);
    const int port = server.listen(listen);
    if (port == 0) {
        std::cerr << "gateway failed to listen on " << listen << '\n';
        return 1;
    }
    std::cout << "listening " << listen << " port " << port << std::endl;
    // Block until the process is killed. Shutdown joins the engine thread.
    for (;;) {
        std::this_thread::sleep_for(std::chrono::hours(24));
    }
}
