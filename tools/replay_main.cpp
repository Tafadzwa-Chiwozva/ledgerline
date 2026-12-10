#include "ledgerline/replay.hpp"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>

namespace {

void usage() {
    std::cerr << "usage: ledgerline-replay [--min N] [--ticks N] [--orders N] [--max-id N]\n"
                 "                         [--quiet] [--check HEX] <orders.txt|orders.bin>\n"
                 "\n"
                 "Text commands:\n"
                 "  N   <seq> <id> <B|S> <price> <qty> <GTC|IOC|FOK>\n"
                 "  MKT <seq> <id> <B|S> <qty> <GTC|IOC|FOK>\n"
                 "  X   <seq> <id>\n"
                 "  M   <seq> <id> <price> <qty>     modify (size decrease keeps priority)\n"
                 "  R   <seq> <id> <price> <qty>     replace (always loses priority)\n"
                 "Prices are integer ticks, or decimals with up to 8 places (100.5).\n"
                 "A binary file starts with magic LLOB, version 1, then count and records.\n";
}

}  // namespace

int main(int argc, char** argv) {
    ledgerline::BookConfig config;
    config.minPrice = ledgerline::Price::fromRaw(0);
    config.tickCount = 1'000'000;
    config.maxOrders = 100'000;
    config.maxOrderId = 1'000'000;
    bool quiet = false;
    std::string check;
    std::string path;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << name << '\n';
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--min") {
            config.minPrice = ledgerline::Price::fromRaw(std::strtoll(need("--min"), nullptr, 10));
        } else if (arg == "--ticks") {
            config.tickCount =
                static_cast<std::uint32_t>(std::strtoul(need("--ticks"), nullptr, 10));
        } else if (arg == "--orders") {
            config.maxOrders =
                static_cast<std::uint32_t>(std::strtoul(need("--orders"), nullptr, 10));
        } else if (arg == "--max-id") {
            config.maxOrderId = std::strtoull(need("--max-id"), nullptr, 10);
        } else if (arg == "--quiet") {
            quiet = true;
        } else if (arg == "--check") {
            check = need("--check");
        } else if (arg == "--help" || arg == "-h") {
            usage();
            return 0;
        } else if (arg.rfind("-", 0) == 0) {
            std::cerr << "unknown flag " << arg << '\n';
            usage();
            return 2;
        } else {
            path = arg;
        }
    }
    if (path.empty()) {
        usage();
        return 2;
    }
    try {
        const ledgerline::ReplayResult result = ledgerline::replayFile(path, config, !quiet);
        if (!result.ok()) {
            std::cerr << result.error << '\n';
            return 1;
        }
        if (quiet) {
            std::cout << result.sha256 << '\n';
        }
        if (!check.empty() && check != result.sha256) {
            std::cerr << "hash mismatch\nexpected " << check << "\nactual   " << result.sha256
                      << '\n';
            return 1;
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
