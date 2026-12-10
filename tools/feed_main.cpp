#include "ledgerline/coinbase_session.hpp"
#include "ledgerline/feed_log.hpp"

#include <fstream>
#include <iostream>
#include <string>

namespace {

void usage() {
    std::cerr << "usage: ledgerline-feed --product BTC-USD [--duration SEC] [--record PATH]\n"
                 "                       [--max-record-bytes N] [--csv PATH]\n"
                 "       ledgerline-feed --probe --product BTC-USD\n"
                 "       ledgerline-feed --replay PATH --product BTC-USD [--expect HEX]\n";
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

void writeSummary(std::ostream& out, const char* name, const ledgerline::HdrHistogram& hist) {
    out << name << ',' << hist.samples() << ',' << hist.valueAt(0.50) << ',' << hist.valueAt(0.99)
        << ',' << hist.valueAt(0.999) << ',' << hist.maximum() << '\n';
}

void writeCdf(std::ostream& out, const char* name, const ledgerline::HdrHistogram& hist) {
    hist.forEach([&](std::uint64_t upper, std::uint64_t cumulative) {
        out << name << ',' << upper << ',' << cumulative << ',' << hist.samples() << '\n';
    });
}

}  // namespace

int main(int argc, char** argv) {
    std::string product = "BTC-USD";
    std::string record;
    std::string csv;
    std::string replay;
    std::string expect;
    int duration = 0;
    std::uint64_t maxRecord = 3'000'000;
    bool probe = false;
    bool sawDuration = false;

    for (int i = 1; i < argc; ++i) {
        std::string value;
        if (argValue(argc, argv, i, "--product", value)) {
            product = value;
        } else if (argValue(argc, argv, i, "--record", value)) {
            record = value;
        } else if (argValue(argc, argv, i, "--csv", value)) {
            csv = value;
        } else if (argValue(argc, argv, i, "--replay", value)) {
            replay = value;
        } else if (argValue(argc, argv, i, "--expect", value)) {
            expect = value;
        } else if (argValue(argc, argv, i, "--duration", value)) {
            duration = std::stoi(value);
            sawDuration = true;
        } else if (argValue(argc, argv, i, "--max-record-bytes", value)) {
            maxRecord = std::stoull(value);
        } else if (std::string(argv[i]) == "--probe") {
            probe = true;
        } else if (std::string(argv[i]) == "--help") {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }

    if (!replay.empty()) {
        const ledgerline::FeedReplayResult result = ledgerline::replayFeedLog(replay, product);
        std::cout << "ok=" << (result.ok ? "1" : "0") << " live=" << (result.live ? "1" : "0")
                  << " digest=" << result.digest << " snapshots=" << result.stats.snapshots
                  << " updates=" << result.stats.appliedUpdates
                  << " heartbeats=" << result.stats.heartbeats << " gaps=" << result.stats.gaps
                  << '\n';
        if (!result.ok) {
            std::cerr << result.reason << '\n';
            return 1;
        }
        if (!expect.empty() && expect != result.digest) {
            std::cerr << "digest mismatch\n";
            return 1;
        }
        return 0;
    }

    ledgerline::CoinbaseSession session(product);
    if (probe) {
        const ledgerline::ProbeReport report = session.probe();
        std::cout << "first_snapshot=" << (report.gotFirstSnapshot ? "1" : "0")
                  << " snapshots_after_duplicate=" << report.snapshotsAfterDuplicate
                  << " snapshot_after_resubscribe="
                  << (report.gotSnapshotAfterResubscribe ? "1" : "0")
                  << " contiguous=" << (report.sequenceContiguous ? "1" : "0")
                  << " messages=" << report.messages << " heartbeats=" << report.heartbeats
                  << " l2=" << report.l2 << '\n'
                  << report.top << '\n'
                  << report.note << '\n';
        return report.gotFirstSnapshot && report.snapshotsAfterDuplicate == 0 &&
                       report.gotSnapshotAfterResubscribe
                   ? 0
                   : 1;
    }

    if (!sawDuration) {
        duration = 30;
    }
    const ledgerline::SessionResult result = session.run(duration, record, maxRecord);
    std::cout << "live=" << (result.live ? "1" : "0") << " bid=" << result.topBid
              << " ask=" << result.topAsk << " messages=" << result.stats.messages
              << " l2=" << result.stats.l2Messages << " heartbeats=" << result.stats.heartbeats
              << " snapshots=" << result.stats.snapshots
              << " updates=" << result.stats.appliedUpdates << " gaps=" << result.stats.gaps
              << " resyncs=" << result.stats.resyncs << " malformed=" << result.stats.malformed
              << " duplicates=" << result.stats.duplicates << " reorders=" << result.stats.reorders
              << " crossed=" << result.stats.crossed << " disconnects=" << result.stats.disconnects
              << " overflows=" << result.overflows << " reconnects=" << result.reconnects
              << " bid_levels=" << result.bidLevels << " ask_levels=" << result.askLevels
              << " last_seq=" << result.lastSequence << " max_frame=" << result.maxFrameBytes
              << " wire_samples=" << result.updates.wire.samples() << '\n';
    if (!csv.empty()) {
        std::ofstream out(csv);
        out << "metric,samples,p50_ns,p99_ns,p99_9_ns,max_ns\n";
        writeSummary(out, "wire_to_book_updates", result.updates.wire);
        writeSummary(out, "queue_updates", result.updates.queue);
        writeSummary(out, "parse_updates", result.updates.parse);
        writeSummary(out, "apply_updates", result.updates.apply);
        writeSummary(out, "wire_to_book_snapshots", result.updates.snapshotWire);
        std::ofstream cdf(csv + ".cdf.csv");
        cdf << "metric,upper_ns,cumulative,samples\n";
        writeCdf(cdf, "wire_to_book_updates", result.updates.wire);
        writeCdf(cdf, "queue_updates", result.updates.queue);
        writeCdf(cdf, "parse_updates", result.updates.parse);
        writeCdf(cdf, "apply_updates", result.updates.apply);
        writeCdf(cdf, "wire_to_book_snapshots", result.updates.snapshotWire);
    }
    return result.live ? 0 : 1;
}
