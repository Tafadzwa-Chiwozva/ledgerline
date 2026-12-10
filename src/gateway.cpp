#include "ledgerline/gateway.hpp"

#include "ledgerline/order_book.hpp"
#include "ledgerline/spsc_ring.hpp"

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <sched.h>
#include <thread>
#include <utility>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

namespace ledgerline {
namespace {

void tryPin(int cpu, const char* who) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<unsigned>(cpu), &set);
    if (sched_setaffinity(0, sizeof(set), &set) == 0) {
        std::cerr << "affinity " << who << " cpu " << cpu << " ok\n";
    } else {
        std::cerr << "affinity " << who << " cpu " << cpu << " errno " << errno << '\n';
    }
}

inline void cpuRelax() noexcept {
#if defined(__x86_64__)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

GatewayEvent toEvent(const Event& event) noexcept {
    GatewayEvent out;
    out.kind = static_cast<std::uint8_t>(event.kind);
    out.reason = static_cast<std::uint8_t>(event.reason);
    out.side = static_cast<std::uint8_t>(event.side);
    out.orderId = event.orderId;
    out.makerId = event.makerId;
    out.takerId = event.takerId;
    out.price = event.price.raw();
    out.quantity = event.quantity;
    out.sequence = event.sequence;
    return out;
}

struct Collector {
    GatewayResult* result = nullptr;
    void on(const Event& event) noexcept {
        if (result->count < kGatewayMaxEvents) {
            result->events[result->count] = toEvent(event);
            ++result->count;
        } else {
            result->truncated = 1;
        }
    }
};

}  // namespace

struct Gateway::Impl {
    static constexpr std::size_t kSlots = 1024;
    static constexpr std::size_t kRing = 4096;
    static constexpr std::size_t kStream = 4096;

    struct Slot {
        alignas(64) std::atomic<std::uint64_t> owner{0};
        alignas(64) std::atomic<std::uint64_t> published{0};
        GatewayResult result{};
    };

    explicit Impl(BookConfig config) : book_(std::move(config)) {}

    BookConfig config() const { return book_.config(); }

    OrderBook book_;
    SpscRing<GatewayCommand, kRing> ring_;
    SpscRing<StreamNote, kStream> stream_;
    Slot slots_[kSlots];
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<GatewayCommand> inbox_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> ingressDone_{false};
    std::atomic<std::uint64_t> next_{1};
    std::atomic<std::uint64_t> streamDrops_{0};
    std::atomic<bool> streamTaken_{false};
    std::thread ingress_;
    std::thread engine_;

    void fillTop(GatewayResult& result) {
        const Quote bid = book_.bestBid();
        const Quote ask = book_.bestAsk();
        result.bidOk = bid.valid ? 1 : 0;
        result.askOk = ask.valid ? 1 : 0;
        result.bestBid = bid.valid ? bid.price.raw() : 0;
        result.bestAsk = ask.valid ? ask.price.raw() : 0;
        result.liveOrders = book_.liveOrders();
    }

    void noteStream(const GatewayResult& result, bool hasEvent, const GatewayEvent& event) {
        StreamNote note;
        note.hasEvent = hasEvent ? 1 : 0;
        note.bidOk = result.bidOk;
        note.askOk = result.askOk;
        note.bestBid = result.bestBid;
        note.bestAsk = result.bestAsk;
        note.event = event;
        note.dropped = streamDrops_.load(std::memory_order_relaxed);
        if (!stream_.tryPush(note)) {
            streamDrops_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void apply(const GatewayCommand& command, GatewayResult& result) {
        result = GatewayResult{};
        Collector sink;
        sink.result = &result;
        const std::uint64_t sequence = command.orderId;
        if (command.op == GatewayCommand::Op::Submit) {
            NewOrder order;
            order.sequence = sequence;
            order.id = command.orderId;
            order.side = command.side == 0 ? Side::Buy : Side::Ask;
            order.price = Price::fromRaw(command.price);
            order.quantity = command.quantity;
            order.type = command.market != 0 ? OrderType::Market : OrderType::Limit;
            if (command.tif == 1) {
                order.tif = TimeInForce::IOC;
            } else if (command.tif == 2) {
                order.tif = TimeInForce::FOK;
            } else {
                order.tif = TimeInForce::GTC;
            }
            book_.add(order, sink);
        } else if (command.op == GatewayCommand::Op::Cancel) {
            CancelRequest request;
            request.sequence = sequence;
            request.id = command.orderId;
            book_.cancel(request, sink);
        } else if (command.op == GatewayCommand::Op::Modify) {
            ModifyRequest request;
            request.sequence = sequence;
            request.id = command.orderId;
            request.price = Price::fromRaw(command.price);
            request.quantity = command.quantity;
            book_.modify(request, sink);
        } else {
            book_.visit([&](Side side, Price price, OrderId id, Quantity qty) {
                if (result.levelCount < kGatewayMaxLevels) {
                    auto& level = result.levels[result.levelCount];
                    level.side = side == Side::Buy ? 0 : 1;
                    level.price = price.raw();
                    level.quantity = qty;
                    level.orderId = id;
                    ++result.levelCount;
                } else {
                    result.levelsTruncated = 1;
                }
            });
        }
        fillTop(result);
        if (command.op != GatewayCommand::Op::Snapshot) {
            if (result.count == 0) {
                noteStream(result, false, GatewayEvent{});
            }
            for (std::uint16_t i = 0; i < result.count; ++i) {
                noteStream(result, true, result.events[i]);
            }
        }
    }

    void publish(const GatewayCommand& command, const GatewayResult& result) {
        Slot& slot = slots_[command.correlation & (kSlots - 1)];
        slot.result = result;
        slot.published.store(command.correlation, std::memory_order_release);
    }

    void ingressMain() {
        tryPin(0, "ingress");
        while (true) {
            GatewayCommand command;
            {
                std::unique_lock lock(mu_);
                cv_.wait(lock, [&] {
                    return stopping_.load(std::memory_order_relaxed) || !inbox_.empty();
                });
                if (inbox_.empty()) {
                    break;
                }
                command = inbox_.front();
                inbox_.pop_front();
            }
            while (!ring_.tryPush(command)) {
                cpuRelax();
            }
        }
        ingressDone_.store(true, std::memory_order_release);
    }

    void engineMain() {
        tryPin(1, "engine");
        while (true) {
            GatewayCommand command;
            if (!ring_.tryPop(command)) {
                if (ingressDone_.load(std::memory_order_acquire)) {
                    if (!ring_.tryPop(command)) {
                        break;
                    }
                } else {
                    cpuRelax();
                    continue;
                }
            }
            GatewayResult result;
            apply(command, result);
            publish(command, result);
        }
    }
};

Gateway::Gateway(BookConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}

Gateway::~Gateway() {
    stop();
}

void Gateway::start() {
    if (impl_->ingress_.joinable()) {
        return;
    }
    impl_->stopping_.store(false, std::memory_order_relaxed);
    impl_->ingressDone_.store(false, std::memory_order_relaxed);
    impl_->ingress_ = std::thread([this] { impl_->ingressMain(); });
    impl_->engine_ = std::thread([this] { impl_->engineMain(); });
}

void Gateway::stop() {
    if (!impl_->ingress_.joinable() && !impl_->engine_.joinable()) {
        return;
    }
    impl_->stopping_.store(true, std::memory_order_release);
    impl_->cv_.notify_all();
    if (impl_->ingress_.joinable()) {
        impl_->ingress_.join();
    }
    if (impl_->engine_.joinable()) {
        impl_->engine_.join();
    }
}

GatewayResult Gateway::roundTrip(GatewayCommand command) {
    const std::uint64_t correlation = impl_->next_.fetch_add(1, std::memory_order_relaxed);
    command.correlation = correlation;
    Impl::Slot& slot = impl_->slots_[correlation & (Impl::kSlots - 1)];
    std::uint64_t expected = 0;
    while (!slot.owner.compare_exchange_weak(expected, correlation, std::memory_order_acquire,
                                             std::memory_order_relaxed)) {
        expected = 0;
        cpuRelax();
    }
    {
        std::lock_guard lock(impl_->mu_);
        if (impl_->stopping_.load(std::memory_order_relaxed)) {
            slot.owner.store(0, std::memory_order_release);
            GatewayResult rejected;
            rejected.rejected = 1;
            return rejected;
        }
        impl_->inbox_.push_back(command);
    }
    impl_->cv_.notify_one();
    while (slot.published.load(std::memory_order_acquire) != correlation) {
        cpuRelax();
    }
    GatewayResult result = slot.result;
    slot.owner.store(0, std::memory_order_release);
    return result;
}

bool Gateway::acquireStream() {
    bool expected = false;
    return impl_->streamTaken_.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed);
}

void Gateway::releaseStream() noexcept {
    impl_->streamTaken_.store(false, std::memory_order_release);
}

bool Gateway::popStream(StreamNote& out) {
    return impl_->stream_.tryPop(out);
}

std::uint64_t Gateway::streamDrops() const noexcept {
    return impl_->streamDrops_.load(std::memory_order_relaxed);
}

}  // namespace ledgerline
