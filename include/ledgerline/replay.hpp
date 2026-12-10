#pragma once

#include "ledgerline/config.hpp"

#include <cstdint>
#include <string>

namespace ledgerline {

struct ReplayResult {
    std::string sha256;
    std::uint64_t commands = 0;
    std::uint64_t events = 0;
    std::string error;

    [[nodiscard]] bool ok() const noexcept { return error.empty(); }
};

// Runs a text or binary order file through OrderBook. `print` writes a
// human-readable event log to stdout. The SHA-256 is over the canonical
// byte stream, so it does not depend on the printer.
[[nodiscard]] ReplayResult replayFile(const std::string& path, BookConfig config, bool print);

}  // namespace ledgerline
