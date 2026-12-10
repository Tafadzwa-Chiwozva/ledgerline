#pragma once

#include "ledgerline/l2_book.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ledgerline {

enum class FeedChannel : std::uint8_t { Unknown, Heartbeats, Level2, Subscriptions };

enum class FeedAnomaly : std::uint8_t {
    None,
    Malformed,
    Gap,
    OutOfOrder,
    Duplicate,
    Crossed,
    Disconnect
};

struct LevelChange {
    bool bid = false;
    std::int64_t price = 0;
    std::int64_t qty = 0;
};

struct FeedEvent {
    bool snapshot = false;
    std::string product;
    std::vector<LevelChange> updates;
};

// One decoded websocket envelope. sequence is the connection counter, shared
// by every channel on that socket, including heartbeats and subscription acks.
struct ParsedEnvelope {
    bool jsonOk = false;
    bool hasSequence = false;
    bool eventsOk = true;
    std::uint64_t sequence = 0;
    FeedChannel channel = FeedChannel::Unknown;
    std::vector<FeedEvent> events;
};

struct FeedStats {
    std::uint64_t messages = 0;
    std::uint64_t l2Messages = 0;
    std::uint64_t heartbeats = 0;
    std::uint64_t appliedUpdates = 0;
    std::uint64_t snapshots = 0;
    std::uint64_t gaps = 0;
    std::uint64_t resyncs = 0;
    std::uint64_t malformed = 0;
    std::uint64_t duplicates = 0;
    std::uint64_t reorders = 0;
    std::uint64_t crossed = 0;
    std::uint64_t ignoredWhileStale = 0;
    std::uint64_t disconnects = 0;
};

struct FeedDecision {
    bool applied = false;
    bool live = false;
    bool resubscribe = false;
    FeedAnomaly anomaly = FeedAnomaly::None;
};

// Applies one product's level2 stream. The book is live only after a snapshot
// that passes the level check and is not crossed. A sequence gap, a crossed
// book, or a malformed envelope clears the book and asks the socket to
// unsubscribe and subscribe again. A duplicate or an older sequence is not
// applied. The book stays live, and the anomaly is counted, because Coinbase
// says a lower sequence can be ignored.
class FeedController {
public:
    explicit FeedController(std::string product) : product_(std::move(product)) {}

    [[nodiscard]] const std::string& product() const noexcept { return product_; }
    [[nodiscard]] bool live() const noexcept { return live_; }
    [[nodiscard]] const L2Book& book() const noexcept { return book_; }
    [[nodiscard]] const FeedStats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool hasSequence() const noexcept { return haveSeq_; }
    [[nodiscard]] std::uint64_t lastSequence() const noexcept { return lastSeq_; }

    FeedDecision onEnvelope(const ParsedEnvelope& msg) {
        FeedDecision decision;
        ++stats_.messages;
        if (!msg.jsonOk || !msg.hasSequence) {
            return invalidate(decision, FeedAnomaly::Malformed);
        }
        if (!haveSeq_) {
            haveSeq_ = true;
            lastSeq_ = msg.sequence;
        } else if (msg.sequence == lastSeq_) {
            ++stats_.duplicates;
            decision.anomaly = FeedAnomaly::Duplicate;
            decision.live = live_;
            return decision;
        } else if (msg.sequence < lastSeq_) {
            ++stats_.reorders;
            decision.anomaly = FeedAnomaly::OutOfOrder;
            decision.live = live_;
            return decision;
        } else if (msg.sequence != lastSeq_ + 1) {
            // The envelope was received, so the counter moves to it. The book
            // does not: anything since lastSeq_ + 1 is missing. A snapshot in
            // this same envelope is a full replace and is the recovery.
            ++stats_.gaps;
            lastSeq_ = msg.sequence;
            if (!(msg.channel == FeedChannel::Level2 && msg.eventsOk && hasSnapshot(msg))) {
                return invalidate(decision, FeedAnomaly::Gap);
            }
        } else {
            lastSeq_ = msg.sequence;
        }

        if (msg.channel == FeedChannel::Heartbeats) {
            ++stats_.heartbeats;
            decision.live = live_;
            return decision;
        }
        if (msg.channel != FeedChannel::Level2) {
            decision.live = live_;
            return decision;
        }
        if (!msg.eventsOk) {
            return invalidate(decision, FeedAnomaly::Malformed);
        }
        ++stats_.l2Messages;
        for (const FeedEvent& event : msg.events) {
            if (event.product != product_) {
                continue;
            }
            if (event.snapshot) {
                if (!installSnapshot(event, decision)) {
                    return decision;
                }
            } else if (!live_) {
                ++stats_.ignoredWhileStale;
            } else if (!applyUpdate(event, decision)) {
                return decision;
            }
        }
        decision.live = live_;
        return decision;
    }

    // The socket dropped. Sequence numbers restart on the next connection.
    // The caller subscribes again from the open handler. This does not itself
    // ask for an unsubscribe, because there is no socket to write to.
    void onDisconnect() {
        haveSeq_ = false;
        lastSeq_ = 0;
        live_ = false;
        resyncOutstanding_ = false;
        book_.clear();
        ++stats_.disconnects;
    }

private:
    static bool hasSnapshot(const ParsedEnvelope& msg) {
        for (const FeedEvent& event : msg.events) {
            if (event.snapshot) {
                return true;
            }
        }
        return false;
    }

    FeedDecision invalidate(FeedDecision& decision, FeedAnomaly anomaly) {
        if (anomaly == FeedAnomaly::Malformed) {
            ++stats_.malformed;
        } else if (anomaly == FeedAnomaly::Crossed) {
            ++stats_.crossed;
        }
        live_ = false;
        book_.clear();
        decision.applied = false;
        decision.live = false;
        decision.anomaly = anomaly;
        if (!resyncOutstanding_) {
            resyncOutstanding_ = true;
            decision.resubscribe = true;
            ++stats_.resyncs;
        }
        return decision;
    }

    bool installSnapshot(const FeedEvent& event, FeedDecision& decision) {
        L2Book next;
        for (const LevelChange& change : event.updates) {
            if (change.price < 0 || change.qty < 0) {
                invalidate(decision, FeedAnomaly::Malformed);
                return false;
            }
            next.setLevel(change.bid, change.price, change.qty);
        }
        if (!levelsMatch(next, event.updates)) {
            invalidate(decision, FeedAnomaly::Malformed);
            return false;
        }
        if (next.crossed()) {
            invalidate(decision, FeedAnomaly::Crossed);
            return false;
        }
        book_ = std::move(next);
        live_ = true;
        resyncOutstanding_ = false;
        ++stats_.snapshots;
        decision.applied = true;
        decision.live = true;
        return true;
    }

    bool applyUpdate(const FeedEvent& event, FeedDecision& decision) {
        for (const LevelChange& change : event.updates) {
            if (change.price < 0 || change.qty < 0) {
                invalidate(decision, FeedAnomaly::Malformed);
                return false;
            }
            book_.setLevel(change.bid, change.price, change.qty);
            if (book_.qtyAt(change.bid, change.price) != (change.qty > 0 ? change.qty : 0)) {
                invalidate(decision, FeedAnomaly::Malformed);
                return false;
            }
        }
        if (book_.crossed()) {
            invalidate(decision, FeedAnomaly::Crossed);
            return false;
        }
        ++stats_.appliedUpdates;
        decision.applied = true;
        decision.live = true;
        return true;
    }

    // Last write for each price wins, matching setLevel. The book must contain
    // those quantities and nothing else.
    static bool levelsMatch(const L2Book& book, const std::vector<LevelChange>& updates) {
        std::map<std::pair<bool, std::int64_t>, std::int64_t> last;
        for (const LevelChange& change : updates) {
            last[{change.bid, change.price}] = change.qty;
        }
        std::size_t liveLevels = 0;
        for (const auto& [key, qty] : last) {
            const std::int64_t want = qty > 0 ? qty : 0;
            if (book.qtyAt(key.first, key.second) != want) {
                return false;
            }
            if (want > 0) {
                ++liveLevels;
            }
        }
        return liveLevels == book.bidLevels() + book.askLevels();
    }

    std::string product_;
    L2Book book_;
    bool haveSeq_ = false;
    bool live_ = false;
    bool resyncOutstanding_ = false;
    std::uint64_t lastSeq_ = 0;
    FeedStats stats_;
};

}  // namespace ledgerline
