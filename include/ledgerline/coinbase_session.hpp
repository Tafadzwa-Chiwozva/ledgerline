#pragma once

#include "ledgerline/feed_controller.hpp"
#include "ledgerline/hdr_histogram.hpp"

#include <cstdint>
#include <string>

namespace ledgerline {

struct FeedLatency {
    HdrHistogram wire;
    HdrHistogram queue;
    HdrHistogram parse;
    HdrHistogram apply;
    std::uint64_t updates = 0;
    std::uint64_t snapshots = 0;
    HdrHistogram snapshotWire;
};

struct ProbeReport {
    bool gotFirstSnapshot = false;
    int snapshotsAfterDuplicate = 0;
    bool gotSnapshotAfterResubscribe = false;
    bool sequenceContiguous = false;
    std::uint64_t messages = 0;
    std::uint64_t heartbeats = 0;
    std::uint64_t l2 = 0;
    std::string top;
    std::string note;
};

struct SessionResult {
    FeedStats stats;
    FeedLatency updates;
    bool live = false;
    std::string topBid;
    std::string topAsk;
    std::uint64_t bidLevels = 0;
    std::uint64_t askLevels = 0;
    std::uint64_t lastSequence = 0;
    std::uint64_t maxFrameBytes = 0;
    std::uint64_t overflows = 0;
    std::uint64_t reconnects = 0;
    std::string digest;
};

// Public market-data socket. No API key. Heartbeats are subscribed so the
// server does not close a quiet book, and so sequence_num is tracked across
// both channels. A duplicate level2 subscribe is not used for recovery:
// unsubscribe, then subscribe, is what produces a fresh snapshot.
class CoinbaseSession {
public:
    static constexpr const char* kUrl = "wss://advanced-trade-ws.coinbase.com";

    explicit CoinbaseSession(std::string product);

    // Blocks for durationSec. recordPath may be empty. maxRecordBytes stops
    // the file at a record boundary so the prefix stays a valid log.
    SessionResult run(int durationSec, const std::string& recordPath, std::uint64_t maxRecordBytes);

    ProbeReport probe();

private:
    std::string product_;
};

}  // namespace ledgerline
