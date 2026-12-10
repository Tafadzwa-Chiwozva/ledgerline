#pragma once

#include "ledgerline/feed_controller.hpp"

#include <cstdint>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>

namespace ledgerline {

struct FeedReplayResult {
    bool ok = false;
    bool live = false;
    std::string digest;
    std::string reason;
    FeedStats stats;
};

// Raw websocket payloads plus the local receive timestamp.
//
//   magic 'L''L''F''3' | u32le version=1
//   repeated: u32le nbytes | u64le recv_ns | nbytes
//
// The book hash does not include the timestamps. Replay is deterministic
// because the bytes are.
class FeedLogWriter {
public:
    bool open(const std::string& path);
    bool write(std::uint64_t recvNs, const char* data, std::uint32_t nbytes);
    void close();
    [[nodiscard]] std::uint64_t bytesWritten() const noexcept { return bytes_; }

private:
    std::ofstream out_;
    std::uint64_t bytes_ = 0;
};

[[nodiscard]] bool readFeedLog(
    const std::string& path,
    const std::function<bool(std::uint64_t recvNs, std::string_view payload)>& onRecord,
    std::string& error);

[[nodiscard]] FeedReplayResult replayFeedLog(const std::string& path, const std::string& product);

}  // namespace ledgerline
