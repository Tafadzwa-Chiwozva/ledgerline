#include "ledgerline/coinbase_session.hpp"

#include "ledgerline/feed_log.hpp"
#include "ledgerline/feed_parse.hpp"
#include "ledgerline/scaled_decimal.hpp"
#include "ledgerline/spsc_ring.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string_view>
#include <thread>

#include <ixwebsocket/IXNetSystem.h>
#include <ixwebsocket/IXWebSocket.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace ledgerline {
namespace {

std::uint64_t monoNs() noexcept {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<std::uint64_t>(ts.tv_nsec);
}

void pauseCpu() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

bool validProduct(std::string_view product) {
    if (product.empty() || product.size() > 32) {
        return false;
    }
    for (char c : product) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string subscribeMessage(std::string_view type, std::string_view channel,
                             std::string_view product, bool withProduct) {
    std::string out = "{\"type\":\"";
    out.append(type);
    out.append("\",\"channel\":\"");
    out.append(channel);
    out.append("\"");
    if (withProduct) {
        out.append(",\"product_ids\":[\"");
        out.append(product);
        out.append("\"]");
    }
    out.push_back('}');
    return out;
}

enum class FrameKind : std::uint8_t { Message, Connected, Disconnected };

struct Frame {
    FrameKind kind = FrameKind::Message;
    std::uint64_t recvNs = 0;
    std::uint64_t enqueueNs = 0;
    std::uint32_t size = 0;
    char* bytes = nullptr;
};

struct Touch {
    std::atomic<std::int64_t> bid{0};
    std::atomic<std::int64_t> bidQty{-1};
    std::atomic<std::int64_t> ask{0};
    std::atomic<std::int64_t> askQty{-1};
};

void publishTouch(const L2Book& book, Touch& touch) {
    if (const auto bid = book.bestBid()) {
        touch.bid.store(bid->price, std::memory_order_relaxed);
        touch.bidQty.store(bid->qty, std::memory_order_relaxed);
    } else {
        touch.bidQty.store(-1, std::memory_order_relaxed);
    }
    if (const auto ask = book.bestAsk()) {
        touch.ask.store(ask->price, std::memory_order_relaxed);
        touch.askQty.store(ask->qty, std::memory_order_relaxed);
    } else {
        touch.askQty.store(-1, std::memory_order_relaxed);
    }
}

std::string topLine(const L2Book& book) {
    const auto bid = book.bestBid();
    const auto ask = book.bestAsk();
    std::string out = "bid ";
    out += bid ? formatScaled(bid->price) + " x " + formatScaled(bid->qty) : std::string("-");
    out += "  ask ";
    out += ask ? formatScaled(ask->price) + " x " + formatScaled(ask->qty) : std::string("-");
    return out;
}

std::string formatTouch(const Touch& touch) {
    std::string out = "bid ";
    const std::int64_t bidQty = touch.bidQty.load(std::memory_order_relaxed);
    const std::int64_t askQty = touch.askQty.load(std::memory_order_relaxed);
    if (bidQty < 0) {
        out += "-";
    } else {
        out += formatScaled(touch.bid.load(std::memory_order_relaxed));
        out += " x ";
        out += formatScaled(bidQty);
    }
    out += "  ask ";
    if (askQty < 0) {
        out += "-";
    } else {
        out += formatScaled(touch.ask.load(std::memory_order_relaxed));
        out += " x ";
        out += formatScaled(askQty);
    }
    return out;
}

struct Net {
    ix::WebSocket socket;
    std::mutex sendMu;
    std::chrono::steady_clock::time_point lastSend{};
    bool haveSent = false;

    void sendLimited(const std::string& payload) {
        std::lock_guard<std::mutex> lock(sendMu);
        const auto now = std::chrono::steady_clock::now();
        if (haveSent) {
            const auto earliest = lastSend + std::chrono::milliseconds(150);
            if (now < earliest) {
                std::this_thread::sleep_for(earliest - now);
            }
        }
        socket.send(payload);
        lastSend = std::chrono::steady_clock::now();
        haveSent = true;
    }

    void subscribeAll(const std::string& product) {
        sendLimited(subscribeMessage("subscribe", "level2", product, true));
        sendLimited(subscribeMessage("subscribe", "heartbeats", product, false));
    }

    void resubscribeLevel2(const std::string& product) {
        sendLimited(subscribeMessage("unsubscribe", "level2", product, true));
        sendLimited(subscribeMessage("subscribe", "level2", product, true));
    }
};

bool pushFrame(SpscRing<Frame, 8192>& ring, Frame frame, const std::atomic<bool>& stop) {
    while (!ring.tryPush(frame)) {
        if (stop.load(std::memory_order_relaxed)) {
            std::free(frame.bytes);
            return false;
        }
        pauseCpu();
    }
    return true;
}

Frame copyMessage(const std::string& text) {
    Frame frame;
    frame.kind = FrameKind::Message;
    frame.recvNs = monoNs();
    if (text.size() > static_cast<std::size_t>(UINT32_MAX)) {
        frame.bytes = nullptr;
        frame.size = 0;
        frame.enqueueNs = frame.recvNs;
        return frame;
    }
    frame.size = static_cast<std::uint32_t>(text.size());
    if (frame.size > 0) {
        frame.bytes = static_cast<char*>(std::malloc(text.size()));
        if (frame.bytes != nullptr) {
            std::memcpy(frame.bytes, text.data(), text.size());
        }
    }
    frame.enqueueNs = monoNs();
    return frame;
}

}  // namespace

CoinbaseSession::CoinbaseSession(std::string product) : product_(std::move(product)) {}

SessionResult CoinbaseSession::run(int durationSec, const std::string& recordPath,
                                   std::uint64_t maxRecordBytes) {
    SessionResult result;
    if (!validProduct(product_) || durationSec <= 0) {
        return result;
    }
    ix::initNetSystem();
    Net net;
    SpscRing<Frame, 8192> ring;
    std::atomic<bool> stop{false};
    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> needReconnect{false};
    std::atomic<std::uint64_t> overflows{0};
    std::atomic<std::uint64_t> opens{0};
    Touch touch;

    FeedLogWriter log;
    const bool recording = !recordPath.empty() && log.open(recordPath);
    bool recordOpen = recording;

    std::thread book([&] {
        FeedController controller(product_);
        FeedParser parser;
        std::uint64_t seenSnapshots = 0;
        while (true) {
            Frame frame;
            if (!ring.tryPop(frame)) {
                if (stop.load(std::memory_order_acquire)) {
                    break;
                }
                pauseCpu();
                continue;
            }
            if (frame.kind == FrameKind::Disconnected) {
                controller.onDisconnect();
                std::free(frame.bytes);
                continue;
            }
            if (frame.kind == FrameKind::Connected) {
                std::free(frame.bytes);
                continue;
            }
            if (frame.size > result.maxFrameBytes) {
                result.maxFrameBytes = frame.size;
            }
            const std::uint64_t dequeued = monoNs();
            if (recordOpen && frame.bytes != nullptr) {
                if (maxRecordBytes > 0 && log.bytesWritten() + 12u + frame.size > maxRecordBytes) {
                    log.close();
                    recordOpen = false;
                } else if (!log.write(frame.recvNs, frame.bytes, frame.size)) {
                    recordOpen = false;
                }
            }
            const ParsedEnvelope envelope =
                frame.bytes == nullptr ? ParsedEnvelope{} : parser.parse(frame.bytes, frame.size);
            const std::uint64_t parsedNs = monoNs();
            const FeedDecision decision = controller.onEnvelope(envelope);
            const std::uint64_t appliedNs = monoNs();
            if (decision.resubscribe) {
                net.resubscribeLevel2(product_);
            }
            const bool isSnapshot =
                decision.applied && controller.stats().snapshots > seenSnapshots;
            if (isSnapshot) {
                seenSnapshots = controller.stats().snapshots;
            }
            if (decision.applied && frame.recvNs != 0 && frame.enqueueNs >= frame.recvNs &&
                dequeued >= frame.enqueueNs && parsedNs >= dequeued && appliedNs >= parsedNs) {
                const std::uint64_t wire = appliedNs - frame.recvNs;
                if (isSnapshot) {
                    result.updates.snapshotWire.record(wire);
                    result.updates.snapshots = seenSnapshots;
                } else {
                    result.updates.wire.record(wire);
                    result.updates.queue.record(dequeued - frame.enqueueNs);
                    result.updates.parse.record(parsedNs - dequeued);
                    result.updates.apply.record(appliedNs - parsedNs);
                    ++result.updates.updates;
                }
            }
            std::free(frame.bytes);
            if (controller.live()) {
                publishTouch(controller.book(), touch);
            }
        }
        result.stats = controller.stats();
        result.live = controller.live();
        if (controller.live()) {
            const auto bid = controller.book().bestBid();
            const auto ask = controller.book().bestAsk();
            if (bid) {
                result.topBid = formatScaled(bid->price);
            }
            if (ask) {
                result.topAsk = formatScaled(ask->price);
            }
            result.digest = bookDigestHex(controller.book());
        }
        result.bidLevels = controller.book().bidLevels();
        result.askLevels = controller.book().askLevels();
        result.lastSequence = controller.hasSequence() ? controller.lastSequence() : 0;
        log.close();
    });

    net.socket.setUrl(kUrl);
    net.socket.disableAutomaticReconnection();
    // A receive-only socket went silent at 19.6 minutes with the TCP session
    // still established and the receive queue empty. A websocket ping keeps
    // the path alive and turns a black hole into an error the reconnect path
    // already handles.
    net.socket.setPingInterval(15);
    net.socket.setOnMessageCallback([&](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            opens.fetch_add(1, std::memory_order_relaxed);
            net.subscribeAll(product_);
            Frame frame;
            frame.kind = FrameKind::Connected;
            frame.enqueueNs = monoNs();
            pushFrame(ring, frame, stop);
            return;
        }
        if (msg->type == ix::WebSocketMessageType::Close ||
            msg->type == ix::WebSocketMessageType::Error) {
            // stop() at the end of the run closes the socket. That is not a
            // feed disconnect, and it must not clear the book before the
            // result is copied. `stop` stays false until the socket thread
            // has finished, so the book thread can drain frames pushed
            // during shutdown.
            if (shuttingDown.load(std::memory_order_relaxed)) {
                return;
            }
            Frame frame;
            frame.kind = FrameKind::Disconnected;
            frame.enqueueNs = monoNs();
            pushFrame(ring, frame, stop);
            needReconnect.store(true, std::memory_order_release);
            return;
        }
        if (msg->type != ix::WebSocketMessageType::Message) {
            return;
        }
        Frame frame = copyMessage(msg->str);
        if (frame.size > 0 && frame.bytes == nullptr) {
            overflows.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (!ring.tryPush(frame)) {
            std::free(frame.bytes);
            overflows.fetch_add(1, std::memory_order_relaxed);
        }
    });

    net.socket.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(durationSec);
    std::string shown;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (needReconnect.exchange(false, std::memory_order_acq_rel)) {
            net.socket.start();
        }
        if (touch.bidQty.load(std::memory_order_relaxed) >= 0 ||
            touch.askQty.load(std::memory_order_relaxed) >= 0) {
            const std::string line = formatTouch(touch);
            if (line != shown) {
                std::cout << line << '\n';
                shown = line;
            }
        }
    }
    shuttingDown.store(true, std::memory_order_release);
    net.socket.stop();
    stop.store(true, std::memory_order_release);
    book.join();
    result.overflows = overflows.load();
    result.reconnects = opens.load() == 0 ? 0 : opens.load() - 1;
    ix::uninitNetSystem();
    return result;
}

ProbeReport CoinbaseSession::probe() {
    ProbeReport report;
    if (!validProduct(product_)) {
        report.note = "invalid product";
        return report;
    }
    ix::initNetSystem();
    Net net;
    SpscRing<Frame, 8192> ring;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> snapshots{0};
    std::atomic<bool> live{false};
    std::atomic<std::uint64_t> gaps{0};
    std::atomic<std::uint64_t> malformed{0};

    std::thread book([&] {
        FeedController controller(product_);
        FeedParser parser;
        while (true) {
            Frame frame;
            if (!ring.tryPop(frame)) {
                if (stop.load(std::memory_order_acquire)) {
                    break;
                }
                pauseCpu();
                continue;
            }
            if (frame.kind != FrameKind::Message || frame.bytes == nullptr) {
                std::free(frame.bytes);
                continue;
            }
            const ParsedEnvelope envelope = parser.parse(frame.bytes, frame.size);
            std::free(frame.bytes);
            controller.onEnvelope(envelope);
            snapshots.store(controller.stats().snapshots, std::memory_order_relaxed);
            live.store(controller.live(), std::memory_order_relaxed);
            gaps.store(controller.stats().gaps, std::memory_order_relaxed);
            malformed.store(controller.stats().malformed, std::memory_order_relaxed);
            if (controller.live()) {
                report.top = topLine(controller.book());
            }
        }
        report.messages = controller.stats().messages;
        report.heartbeats = controller.stats().heartbeats;
        report.l2 = controller.stats().l2Messages;
    });

    net.socket.setUrl(kUrl);
    net.socket.disableAutomaticReconnection();
    net.socket.setPingInterval(15);
    net.socket.setOnMessageCallback([&](const ix::WebSocketMessagePtr& msg) {
        if (msg->type == ix::WebSocketMessageType::Open) {
            net.subscribeAll(product_);
            return;
        }
        if (msg->type != ix::WebSocketMessageType::Message) {
            return;
        }
        Frame frame = copyMessage(msg->str);
        if (frame.bytes == nullptr && frame.size > 0) {
            return;
        }
        if (!ring.tryPush(frame)) {
            std::free(frame.bytes);
        }
    });
    net.socket.start();

    const auto waitUntil = [&](auto pred, std::chrono::seconds limit) {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < end) {
            if (pred()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return pred();
    };
    report.gotFirstSnapshot =
        waitUntil([&] { return live.load(std::memory_order_relaxed); }, std::chrono::seconds(20));
    const auto snapsAfterFirst = snapshots.load(std::memory_order_relaxed);
    if (report.gotFirstSnapshot) {
        net.sendLimited(subscribeMessage("subscribe", "level2", product_, true));
        std::this_thread::sleep_for(std::chrono::seconds(3));
        const auto afterDup = snapshots.load(std::memory_order_relaxed);
        report.snapshotsAfterDuplicate =
            static_cast<int>(afterDup > snapsAfterFirst ? afterDup - snapsAfterFirst : 0);
        net.resubscribeLevel2(product_);
        report.gotSnapshotAfterResubscribe = waitUntil(
            [&] {
                return snapshots.load(std::memory_order_relaxed) > snapsAfterFirst &&
                       live.load(std::memory_order_relaxed);
            },
            std::chrono::seconds(8));
    }
    net.socket.stop();
    stop.store(true, std::memory_order_release);
    book.join();
    report.sequenceContiguous =
        gaps.load(std::memory_order_relaxed) == 0 && malformed.load(std::memory_order_relaxed) == 0;
    if (!report.gotFirstSnapshot) {
        report.note = "no snapshot";
    } else if (report.snapshotsAfterDuplicate != 0) {
        report.note = "duplicate subscribe produced a snapshot";
    } else if (!report.gotSnapshotAfterResubscribe) {
        report.note = "unsubscribe/subscribe did not produce a snapshot";
    } else {
        report.note = "duplicate subscribe added no snapshot; unsubscribe then subscribe did";
    }
    ix::uninitNetSystem();
    return report;
}

}  // namespace ledgerline
