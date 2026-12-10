// Open-loop latency harness.
//
// Each message has an intended send time, origin + i / rate. The recorded
// latency is completion time minus that intended time, so a run that falls
// behind carries the delay into the next sample (no coordinated omission).
// The command stream is built before the clock starts. A 500-message warmup
// is excluded from the histogram.
//
// --service runs the same stream in a closed loop for perf stat. Those
// samples are service time (completion minus start), not open-loop response
// time, and are written only when --csv is set in that mode.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ledgerline/hdr_histogram.hpp"
#include "ledgerline/load_mix.hpp"
#include "ledgerline/order_book.hpp"
#include "ledgerline/reference_book.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sched.h>
#include <string>
#include <string_view>
#include <time.h>
#include <unistd.h>
#include <vector>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace {

std::uint64_t rdtsc() noexcept {
    unsigned lo = 0;
    unsigned hi = 0;
    asm volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi)::"memory");
    return (static_cast<std::uint64_t>(hi) << 32) | lo;
}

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
    /* nothing */
#endif
}

void pinCore(int core) {
    if (core < 0) {
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<std::size_t>(core), &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
        std::cerr << "sched_setaffinity(" << core << ") failed\n";
    }
}

struct HwCount {
    const char* name;
    std::uint64_t config;
    int fd = -1;
    std::uint64_t raw = 0;
    std::uint64_t timeEnabled = 0;
    std::uint64_t timeRunning = 0;
};

int perfOpen(std::uint64_t config, int leader) {
    perf_event_attr attr{};
    attr.type = PERF_TYPE_HARDWARE;
    attr.size = sizeof(attr);
    attr.config = config;
    attr.disabled = 0;
    if (leader < 0) {
        attr.disabled = 1;
    }
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    attr.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
    return static_cast<int>(syscall(__NR_perf_event_open, &attr, 0, -1, leader, 0));
}

struct HwCounters {
    HwCount events[6] = {
        {"cycles", PERF_COUNT_HW_CPU_CYCLES},
        {"instructions", PERF_COUNT_HW_INSTRUCTIONS},
        {"cache_references", PERF_COUNT_HW_CACHE_REFERENCES},
        {"cache_misses", PERF_COUNT_HW_CACHE_MISSES},
        {"branches", PERF_COUNT_HW_BRANCH_INSTRUCTIONS},
        {"branch_misses", PERF_COUNT_HW_BRANCH_MISSES},
    };
    bool ok = false;

    bool openAll() {
        events[0].fd = perfOpen(events[0].config, -1);
        if (events[0].fd < 0) {
            return false;
        }
        ok = true;
        for (int i = 1; i < 6; ++i) {
            events[i].fd = perfOpen(events[i].config, events[0].fd);
            if (events[i].fd < 0) {
                ok = false;
            }
        }
        return events[0].fd >= 0;
    }

    void start() const {
        if (events[0].fd >= 0) {
            ioctl(events[0].fd, PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
            ioctl(events[0].fd, PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
        }
    }

    void stop() {
        if (events[0].fd >= 0) {
            ioctl(events[0].fd, PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
        }
        for (HwCount& event : events) {
            if (event.fd < 0) {
                continue;
            }
            std::uint64_t buf[3] = {};
            if (read(event.fd, buf, sizeof(buf)) == static_cast<ssize_t>(sizeof(buf))) {
                event.raw = buf[0];
                event.timeEnabled = buf[1];
                event.timeRunning = buf[2];
            }
        }
    }

    [[nodiscard]] double scaled(const HwCount& event) const {
        if (event.timeRunning == 0) {
            return static_cast<double>(event.raw);
        }
        return static_cast<double>(event.raw) * static_cast<double>(event.timeEnabled) /
               static_cast<double>(event.timeRunning);
    }

    ~HwCounters() {
        for (HwCount& event : events) {
            if (event.fd >= 0) {
                close(event.fd);
            }
        }
    }
};

struct RunStats {
    ledgerline::HdrHistogram hist;
    std::uint64_t late = 0;
    std::uint64_t wallNs = 0;
    std::uint32_t live = 0;
    std::uint64_t events = 0;
    std::uint64_t ops = 0;
    std::uint64_t cycles = 0;
};

template <typename Book>
RunStats runOpen(Book& book, const ledgerline::MixStream& stream, std::uint64_t rate,
                 std::size_t warmup) {
    ledgerline::CountSink sink;
    std::uint64_t seq = 1;
    for (const ledgerline::MixCommand& command : stream.prefill) {
        ledgerline::applyMix(book, command, seq++, sink);
    }
    const std::size_t n = stream.measured.size();
    const std::size_t begin = warmup < n ? warmup : 0;
    for (std::size_t i = 0; i < begin; ++i) {
        ledgerline::applyMix(book, stream.measured[i], seq++, sink);
    }

    RunStats stats;
    const std::uint64_t origin = monoNs() + 200000ull;
    std::uint64_t last = origin;
    for (std::size_t i = begin; i < n; ++i) {
        const std::uint64_t intended = origin + ((i - begin) * 1000000000ull) / rate;
        std::uint64_t now = monoNs();
        if (now < intended) {
            do {
                pauseCpu();
                now = monoNs();
            } while (now < intended);
        } else {
            ++stats.late;
        }
        ledgerline::applyMix(book, stream.measured[i], seq++, sink);
        last = monoNs();
        stats.hist.record(last - intended);
    }
    stats.wallNs = last - origin;
    stats.live = book.liveOrders();
    stats.events = sink.events;
    return stats;
}

template <typename Book>
RunStats runService(Book& book, const ledgerline::MixStream& stream, HwCounters* counters) {
    ledgerline::CountSink sink;
    std::uint64_t seq = 1;
    for (const ledgerline::MixCommand& command : stream.prefill) {
        ledgerline::applyMix(book, command, seq++, sink);
    }
    RunStats stats;
    stats.ops = stream.measured.size();
    if (counters != nullptr) {
        counters->start();
    }
    const std::uint64_t t0 = monoNs();
    // No per-message clock. rdtsc is what this VM exposes; the PMU is not.
    const std::uint64_t c0 = rdtsc();
    for (const ledgerline::MixCommand& command : stream.measured) {
        ledgerline::applyMix(book, command, seq++, sink);
    }
    stats.cycles = rdtsc() - c0;
    stats.wallNs = monoNs() - t0;
    if (counters != nullptr) {
        counters->stop();
    }
    stats.live = book.liveOrders();
    stats.events = sink.events;
    return stats;
}

void writeCdf(std::ostream& out, std::string_view book, std::string_view window,
              std::uint64_t offered, const ledgerline::HdrHistogram& hist) {
    const std::uint64_t total = hist.samples();
    if (total == 0) {
        return;
    }
    std::uint64_t next = 1;
    const std::uint64_t step = std::max<std::uint64_t>(total / 200u, 1u);
    hist.forEach([&](std::uint64_t upper, std::uint64_t cumulative) {
        if (cumulative < next && cumulative != total) {
            return;
        }
        out << book << ',' << window << ',' << offered << ',' << upper << ','
            << (static_cast<double>(cumulative) / static_cast<double>(total)) << '\n';
        next = cumulative + step;
    });
}

void writeRow(std::ostream& out, std::string_view book, std::string_view window,
              std::string_view mode, std::uint64_t offered, const RunStats& stats) {
    const std::uint64_t samples = stats.hist.samples() == 0 ? stats.ops : stats.hist.samples();
    const std::uint64_t p50 = stats.hist.samples() == 0
                                  ? (stats.ops == 0 ? 0 : stats.wallNs / stats.ops)
                                  : stats.hist.valueAt(0.50);
    const std::uint64_t p99 = stats.hist.samples() == 0 ? 0 : stats.hist.valueAt(0.99);
    const std::uint64_t p999 = stats.hist.samples() == 0 ? 0 : stats.hist.valueAt(0.999);
    const std::uint64_t p9999 = stats.hist.samples() == 0 ? 0 : stats.hist.valueAt(0.9999);
    const std::uint64_t maxv = stats.hist.samples() == 0 ? p50 : stats.hist.maximum();
    const double achieved =
        stats.wallNs == 0 ? 0.0
                          : static_cast<double>(samples) * 1e9 / static_cast<double>(stats.wallNs);
    const double lateFrac =
        samples == 0 ? 0.0 : static_cast<double>(stats.late) / static_cast<double>(samples);
    out << book << ',' << window << ',' << mode << ',' << offered << ',' << samples << ',' << p50
        << ',' << p99 << ',' << p999 << ',' << p9999 << ',' << maxv << ',' << achieved << ','
        << lateFrac << ',' << stats.live << ',' << stats.events << ',' << stats.cycles << ','
        << (stats.ops == 0 ? 0.0
                           : static_cast<double>(stats.cycles) / static_cast<double>(stats.ops))
        << '\n';
}

bool parseU64(std::string_view text, std::uint64_t& out) {
    const char* begin = text.data();
    const char* end = begin + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, out);
    return ec == std::errc{} && ptr == end;
}

void usage() {
    std::cerr
        << "usage: ledgerline-open-loop [--book fast|map|both] [--window tight|wide|both]\n"
           "              [--messages N] [--warmup N] [--rates r1,r2,...] [--seed N]\n"
           "              [--core N] [--service] [--service-reps N] [--csv path] [--cdf path]\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string bookSel = "both";
    std::string windowSel = "both";
    std::size_t messages = 300000;
    std::size_t warmup = 500;
    std::uint64_t seed = 23;
    int core = 1;
    bool service = false;
    int serviceReps = 1;
    std::string csvPath;
    std::string cdfPath;
    std::vector<std::uint64_t> rates = {500000,  1000000,  2000000,  4000000, 6000000,
                                        8000000, 10000000, 14000000, 20000000};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto need = [&](std::string_view flag) -> std::string_view {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << flag << '\n';
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--book") {
            bookSel = std::string(need(arg));
        } else if (arg == "--window") {
            windowSel = std::string(need(arg));
        } else if (arg == "--messages") {
            std::uint64_t value = 0;
            if (!parseU64(need(arg), value) || value == 0) {
                return 2;
            }
            messages = static_cast<std::size_t>(value);
        } else if (arg == "--warmup") {
            std::uint64_t value = 0;
            if (!parseU64(need(arg), value)) {
                return 2;
            }
            warmup = static_cast<std::size_t>(value);
        } else if (arg == "--seed") {
            if (!parseU64(need(arg), seed)) {
                return 2;
            }
        } else if (arg == "--core") {
            std::uint64_t value = 0;
            if (!parseU64(need(arg), value)) {
                return 2;
            }
            core = static_cast<int>(value);
        } else if (arg == "--csv") {
            csvPath = std::string(need(arg));
        } else if (arg == "--cdf") {
            cdfPath = std::string(need(arg));
        } else if (arg == "--service") {
            service = true;
        } else if (arg == "--service-reps") {
            service = true;
            serviceReps = std::stoi(std::string(need(arg)));
            if (serviceReps < 1) {
                return 2;
            }
        } else if (arg == "--rates") {
            rates.clear();
            std::string_view list = need(arg);
            while (!list.empty()) {
                const auto comma = list.find(',');
                const std::string_view piece = list.substr(0, comma);
                std::uint64_t value = 0;
                if (!parseU64(piece, value) || value == 0) {
                    return 2;
                }
                rates.push_back(value);
                if (comma == std::string_view::npos) {
                    break;
                }
                list.remove_prefix(comma + 1);
            }
        } else if (arg == "--help") {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }

    pinCore(core);
    const int perLevel = 64;
    const std::uint64_t maxId = static_cast<std::uint64_t>(messages) +
                                static_cast<std::uint64_t>(ledgerline::kMixLevels * perLevel * 2) +
                                8u;
    std::cerr << "building mix, messages=" << messages << " seed=" << seed << '\n';
    const ledgerline::MixStream stream = ledgerline::buildMix(seed, messages, perLevel);
    std::cerr << "prefill=" << stream.prefill.size() << " expected_live=" << stream.expectedLive
              << '\n';

    std::ofstream file;
    std::ofstream cdf;
    std::ostream* out = &std::cout;
    if (!csvPath.empty()) {
        file.open(csvPath);
        if (!file) {
            std::cerr << "cannot write " << csvPath << '\n';
            return 1;
        }
        out = &file;
    }
    if (!cdfPath.empty()) {
        cdf.open(cdfPath);
        if (!cdf) {
            std::cerr << "cannot write " << cdfPath << '\n';
            return 1;
        }
        cdf << "book,window,offered_msgs_per_s,latency_ns,cdf\n";
    }
    *out << "book,window,mode,offered_msgs_per_s,samples,p50_ns,p99_ns,p99_9_ns,p99_99_ns,"
            "max_ns,achieved_msgs_per_s,late_fraction,live_orders,events,cycles,cycles_per_op\n";

    const bool wantFast = bookSel == "fast" || bookSel == "both";
    const bool wantMap = bookSel == "map" || bookSel == "both";
    const bool wantTight = windowSel == "tight" || windowSel == "both";
    const bool wantWide = windowSel == "wide" || windowSel == "both";

    auto one = [&](auto& book, std::string_view name, std::string_view window) {
        if (service) {
            HwCounters counters;
            const bool have = counters.openAll();
            if (!have) {
                std::cerr << "perf_event_open failed; hardware counters unavailable\n";
            }
            const RunStats stats = runService(book, stream, have ? &counters : nullptr);
            writeRow(*out, name, window, "service", 0, stats);
            if (have) {
                std::cout << "counters " << name << ' ' << window;
                for (const HwCount& event : counters.events) {
                    std::cout << ' ' << event.name << '='
                              << static_cast<std::uint64_t>(counters.scaled(event));
                }
                const double cycles = counters.scaled(counters.events[0]);
                const double instr = counters.scaled(counters.events[1]);
                if (cycles > 0) {
                    std::cout << " ipc=" << (instr / cycles);
                }
                std::cout << '\n';
            }
            const double cyc =
                stats.ops == 0 ? 0.0
                               : static_cast<double>(stats.cycles) / static_cast<double>(stats.ops);
            std::cerr << name << ' ' << window
                      << " service_mean_ns=" << (stats.ops == 0 ? 0 : stats.wallNs / stats.ops)
                      << " cycles_per_op=" << cyc << " live=" << stats.live << '\n';
            return;
        }
        for (const std::uint64_t rate : rates) {
            const RunStats stats = runOpen(book, stream, rate, warmup);
            writeRow(*out, name, window, "open", rate, stats);
            if (cdf.is_open()) {
                writeCdf(cdf, name, window, rate, stats.hist);
            }
            std::cerr << name << ' ' << window << " offered=" << rate
                      << " p50=" << stats.hist.valueAt(0.50)
                      << "ns p99=" << stats.hist.valueAt(0.99)
                      << "ns p99.9=" << stats.hist.valueAt(0.999)
                      << "ns p99.99=" << stats.hist.valueAt(0.9999)
                      << "ns max=" << stats.hist.maximum() << "ns late=" << stats.late << '\n';
        }
    };

    auto windows = [&](bool fast) {
        const int reps = service ? serviceReps : 1;
        for (int rep = 0; rep < reps; ++rep) {
            if (wantTight) {
                auto config = ledgerline::mixConfig(true, maxId);
                if (fast) {
                    ledgerline::OrderBook book(config);
                    one(book, "fast", "tight");
                } else {
                    ledgerline::ReferenceBook book(config);
                    one(book, "map", "tight");
                }
            }
            if (wantWide) {
                auto config = ledgerline::mixConfig(false, maxId);
                if (fast) {
                    ledgerline::OrderBook book(config);
                    one(book, "fast", "wide");
                } else {
                    ledgerline::ReferenceBook book(config);
                    one(book, "map", "wide");
                }
            }
        }
    };
    if (wantFast) {
        windows(true);
    }
    if (wantMap) {
        windows(false);
    }
    return 0;
}
