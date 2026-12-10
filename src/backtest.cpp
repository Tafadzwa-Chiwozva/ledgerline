#include "ledgerline/backtest.hpp"

#include "ledgerline/feed_log.hpp"
#include "ledgerline/feed_parse.hpp"
#include "ledgerline/scaled_decimal.hpp"
#include "ledgerline/sha256.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace ledgerline {
namespace {

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
std::int64_t mulDiv(std::int64_t a, std::int64_t b, std::int64_t divisor) noexcept {
    return static_cast<std::int64_t>((static_cast<__int128>(a) * static_cast<__int128>(b)) /
                                     divisor);
}
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

std::string hexDigest(const Sha256& sha) {
    const auto dig = sha.digest();
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (std::size_t i = 0; i < dig.size(); ++i) {
        out[i * 2] = kHex[dig[i] >> 4];
        out[i * 2 + 1] = kHex[dig[i] & 0x0f];
    }
    return out;
}

void addLine(Sha256& sha, const std::string& line) {
    sha.update(line);
    sha.update("\n");
}

int obiMilli(const L2Book& book, int levels) {
    if (levels < 1) {
        levels = 1;
    }
    std::int64_t bid = 0;
    std::int64_t ask = 0;
    int seen = 0;
    book.forEachBid([&](std::int64_t, std::int64_t qty) {
        if (seen < levels) {
            bid += qty;
            ++seen;
        }
    });
    seen = 0;
    book.forEachAsk([&](std::int64_t, std::int64_t qty) {
        if (seen < levels) {
            ask += qty;
            ++seen;
        }
    });
    const std::int64_t den = bid + ask;
    if (den <= 0) {
        return 0;
    }
    return static_cast<int>(mulDiv(bid - ask, 1000, den));
}

int spreadMilli(const L2Book& book) {
    const auto bid = book.bestBid();
    const auto ask = book.bestAsk();
    if (!bid || !ask) {
        return 0;
    }
    const std::int64_t mid = (bid->price + ask->price) / 2;
    if (mid <= 0) {
        return 0;
    }
    return static_cast<int>(mulDiv(ask->price - bid->price, 1000, mid));
}

Intent obiIntent(const L2Book& book, const BacktestConfig& cfg) {
    const int obi = obiMilli(book, cfg.levels);
    if (obi >= cfg.takeMilli) {
        return Intent::TakerBuy;
    }
    if (obi <= -cfg.takeMilli) {
        return Intent::TakerSell;
    }
    if (obi >= cfg.makeMilli) {
        return Intent::MakerBuy;
    }
    if (obi <= -cfg.makeMilli) {
        return Intent::MakerSell;
    }
    return Intent::None;
}

bool tradedThrough(const L2Book& book, bool buy, std::int64_t price) {
    if (buy) {
        const auto best = book.bestBid();
        return !best || best->price < price;
    }
    const auto best = book.bestAsk();
    return !best || best->price > price;
}

bool wouldCross(const L2Book& book, bool buy, std::int64_t price) {
    if (buy) {
        const auto ask = book.bestAsk();
        return ask && price >= ask->price;
    }
    const auto bid = book.bestBid();
    return bid && price <= bid->price;
}

struct Working {
    bool present = false;
    bool buy = false;
    bool maker = false;
    bool active = false;
    bool cancelling = false;
    std::uint64_t decisionNs = 0;
    std::uint64_t arrivalNs = 0;
    std::uint64_t cancelNs = 0;
    std::int64_t price = 0;
    std::int64_t qty = 0;
};

struct Account {
    bool seeded = false;
    std::int64_t base = 0;
    std::int64_t quote = 0;
    std::int64_t initialBase = 0;
    std::int64_t initialQuote = 0;
    std::int64_t lastMid = 0;
    std::int64_t overlayQty = 0;
    std::int64_t overlayCost = 0;
    std::int64_t fees = 0;
    std::int64_t turnover = 0;
    int closes = 0;
    int winningCloses = 0;
    std::vector<FillEvent> fills;
    std::vector<std::int64_t> secondMarks;
    std::uint64_t lastSecond = 0;
    bool haveSecond = false;
};

std::int64_t mark(const Account& account) noexcept {
    if (!account.seeded) {
        return 0;
    }
    return (account.quote - account.initialQuote) +
           mulDiv(account.base - account.initialBase, account.lastMid, kDecimalScale);
}

void noteSecond(Account& account, std::uint64_t now) {
    if (!account.seeded) {
        return;
    }
    const std::uint64_t sec = now / 1000000000ull;
    const std::int64_t pnl = mark(account);
    if (!account.haveSecond) {
        account.haveSecond = true;
        account.lastSecond = sec;
        account.secondMarks.push_back(pnl);
        return;
    }
    if (sec != account.lastSecond) {
        account.lastSecond = sec;
        account.secondMarks.push_back(pnl);
    } else {
        account.secondMarks.back() = pnl;
    }
}

bool seedAccount(Account& account, const L2Book& book, std::int64_t qty) {
    const auto bid = book.bestBid();
    const auto ask = book.bestAsk();
    if (!bid || !ask || book.crossed()) {
        return false;
    }
    const std::int64_t mid = (bid->price + ask->price) / 2;
    const std::int64_t touch = mulDiv(ask->price, qty, kDecimalScale);
    if (mid <= 0 || qty <= 0 || touch <= 0 ||
        touch > std::numeric_limits<std::int64_t>::max() / 2) {
        return false;
    }
    // Spot, no borrow. Base starts at one clip, so one sell fits and a second
    // does not. Quote starts at two clips at the ask, so one buy fits even
    // when the arrival ask is higher than the decision ask, until the cash
    // runs out. A buy that does not fit is killed.
    account = Account{};
    account.seeded = true;
    account.initialBase = qty;
    account.base = qty;
    account.initialQuote = touch * 2;
    account.quote = account.initialQuote;
    account.lastMid = mid;
    return true;
}

void rememberMid(Account& account, const L2Book& book) {
    const auto bid = book.bestBid();
    const auto ask = book.bestAsk();
    if (!bid || !ask || book.crossed()) {
        return;
    }
    account.lastMid = (bid->price + ask->price) / 2;
}

// Spot account: start holding one clip and enough quote to buy one more.
// A sell cannot take base below zero. A buy cannot take base above two clips
// and cannot spend quote the account does not have. There is no borrow.
bool fillOrder(Account& account, const BacktestConfig& cfg, const Working& order,
               std::int64_t price, bool maker, std::uint64_t now) {
    const std::int64_t qty = order.qty;
    const std::int64_t notional = mulDiv(price, qty, kDecimalScale);
    if (notional <= 0) {
        return false;
    }
    const int ppm = maker ? cfg.makerPpm : cfg.takerPpm;
    const std::int64_t fee = ppm >= 0 ? feeAtomsPpm(notional, ppm)
                                      : feeAtoms(notional, maker ? cfg.makerBps : cfg.takerBps);
    if (order.buy) {
        if (account.base + qty > account.initialBase * 2) {
            return false;
        }
        if (account.quote < notional + fee) {
            return false;
        }
    } else if (account.base < qty) {
        return false;
    }

    const std::int64_t prev = account.overlayQty;
    if (order.buy) {
        account.quote -= notional + fee;
        account.base += qty;
    } else {
        account.quote += notional - fee;
        account.base -= qty;
    }
    account.fees += fee;
    account.turnover += notional;

    const bool reducing = prev != 0 && ((prev > 0) != order.buy);
    if (reducing) {
        const std::int64_t closed = std::min(prev > 0 ? prev : -prev, qty);
        const std::int64_t absPrev = prev > 0 ? prev : -prev;
        const std::int64_t released = mulDiv(account.overlayCost, closed, absPrev);
        const std::int64_t feeClosed = mulDiv(fee, closed, qty);
        const std::int64_t notionalClosed = mulDiv(price, closed, kDecimalScale);
        const std::int64_t realized = prev > 0 ? notionalClosed - feeClosed - released
                                               : released - (notionalClosed + feeClosed);
        ++account.closes;
        if (realized > 0) {
            ++account.winningCloses;
        }
        account.overlayCost -= released;
        account.overlayQty += order.buy ? closed : -closed;
        const std::int64_t leftover = qty - closed;
        if (leftover > 0) {
            const std::int64_t feeLeft = fee - feeClosed;
            const std::int64_t notionalLeft = mulDiv(price, leftover, kDecimalScale);
            account.overlayCost += order.buy ? notionalLeft + feeLeft : notionalLeft - feeLeft;
            account.overlayQty += order.buy ? leftover : -leftover;
        }
    } else if (order.buy) {
        account.overlayCost += notional + fee;
        account.overlayQty += qty;
    } else {
        account.overlayCost += notional - fee;
        account.overlayQty -= qty;
    }

    FillEvent event;
    event.decisionNs = order.decisionNs;
    event.arrivalNs = now;
    event.buy = order.buy;
    event.maker = maker;
    event.price = price;
    event.qty = qty;
    event.fee = fee;
    account.fills.push_back(event);
    return true;
}

bool sameWish(const Working& order, Intent intent, std::int64_t makerPrice) {
    if (!order.present || order.cancelling) {
        return false;
    }
    if (intent == Intent::TakerBuy) {
        return order.buy && !order.maker;
    }
    if (intent == Intent::TakerSell) {
        return !order.buy && !order.maker;
    }
    if (intent == Intent::MakerBuy) {
        return order.buy && order.maker && order.price == makerPrice;
    }
    if (intent == Intent::MakerSell) {
        return !order.buy && order.maker && order.price == makerPrice;
    }
    return false;
}

struct RunResult {
    BacktestStats stats;
};

RunResult execute(const std::string& path, const BacktestConfig& cfg, const SignalFn& signal) {
    RunResult out;
    if (cfg.orderQty <= 0 || cfg.makerBps < 0 || cfg.takerBps < 0 || cfg.product.empty()) {
        out.stats.reason = "bad config";
        return out;
    }
    FeedController controller(cfg.product);
    FeedParser parser;
    Account account;
    Working working;
    bool sawLive = false;
    std::string error;
    const bool read = readFeedLog(
        path,
        [&](std::uint64_t now, std::string_view payload) {
            if (now >= cfg.decisionUntil) {
                return true;
            }
            const ParsedEnvelope envelope = parser.parse(payload.data(), payload.size());
            controller.onEnvelope(envelope);
            if (!controller.live() || controller.book().crossed()) {
                working = Working{};
                return true;
            }
            const L2Book& book = controller.book();
            if (!sawLive) {
                sawLive = true;
                out.stats.firstNs = now;
            }
            out.stats.lastNs = now;
            ++out.stats.liveEvents;

            const bool tradable = now >= cfg.decisionFrom;
            if (tradable) {
                ++out.stats.windowEvents;
            }
            if (tradable && !account.seeded) {
                if (!seedAccount(account, book, cfg.orderQty)) {
                    return true;
                }
            }
            if (account.seeded && tradable) {
                rememberMid(account, book);
            }

            auto drop = [&] { working = Working{}; };
            if (working.present && account.seeded && tradable && now >= working.arrivalNs) {
                if (!working.maker) {
                    const auto touch = working.buy ? book.bestAsk() : book.bestBid();
                    if (touch) {
                        fillOrder(account, cfg, working, touch->price, false, now);
                    }
                    drop();
                } else if (!working.active) {
                    if (wouldCross(book, working.buy, working.price) ||
                        tradedThrough(book, working.buy, working.price)) {
                        drop();
                    } else {
                        working.active = true;
                    }
                } else if (tradedThrough(book, working.buy, working.price)) {
                    fillOrder(account, cfg, working, working.price, true, now);
                    drop();
                }
            }
            if (working.present && working.cancelling && now >= working.cancelNs &&
                working.present) {
                drop();
            }
            if (account.seeded && tradable) {
                noteSecond(account, now);
            }
            if (!tradable || !account.seeded) {
                return true;
            }
            const Intent intent = signal(now, book, account.base, account.initialBase);
            std::int64_t makerPrice = 0;
            if (intent == Intent::MakerBuy) {
                if (const auto bid = book.bestBid()) {
                    makerPrice = bid->price;
                }
            } else if (intent == Intent::MakerSell) {
                if (const auto ask = book.bestAsk()) {
                    makerPrice = ask->price;
                }
            }
            if (working.present) {
                if (!sameWish(working, intent, makerPrice) && !working.cancelling) {
                    working.cancelling = true;
                    working.cancelNs = now + cfg.latencyNs;
                }
                return true;
            }
            if (intent == Intent::None) {
                return true;
            }
            if ((intent == Intent::MakerBuy || intent == Intent::MakerSell) && makerPrice <= 0) {
                return true;
            }
            working.present = true;
            working.decisionNs = now;
            working.arrivalNs = now + cfg.latencyNs;
            working.qty = cfg.orderQty;
            working.buy = intent == Intent::TakerBuy || intent == Intent::MakerBuy;
            working.maker = intent == Intent::MakerBuy || intent == Intent::MakerSell;
            working.price = makerPrice;
            if (working.arrivalNs <= now) {
                if (!working.maker) {
                    const auto touch = working.buy ? book.bestAsk() : book.bestBid();
                    if (touch) {
                        fillOrder(account, cfg, working, touch->price, false, now);
                    }
                    drop();
                } else if (wouldCross(book, working.buy, working.price)) {
                    drop();
                } else {
                    working.active = true;
                }
            }
            return true;
        },
        error);
    if (!read) {
        out.stats.reason = error.empty() ? "log read failed" : error;
        return out;
    }
    if (!account.seeded) {
        out.stats.reason = "no two-sided book in the window";
        out.stats.gaps = controller.stats().gaps;
        return out;
    }
    out.stats.ok = true;
    out.stats.pnl = mark(account);
    out.stats.fees = account.fees;
    out.stats.turnover = account.turnover;
    out.stats.endBase = account.base;
    out.stats.flatBase = account.initialBase;
    out.stats.endMid = account.lastMid;
    out.stats.fills = static_cast<int>(account.fills.size());
    out.stats.closes = account.closes;
    out.stats.winningCloses = account.winningCloses;
    out.stats.gaps = controller.stats().gaps;
    out.stats.events = std::move(account.fills);
    for (const FillEvent& event : out.stats.events) {
        if (event.maker) {
            ++out.stats.makerFills;
        } else {
            ++out.stats.takerFills;
        }
    }
    if (account.secondMarks.size() >= 2) {
        double sum = 0;
        const int n = static_cast<int>(account.secondMarks.size()) - 1;
        std::vector<double> rets;
        rets.reserve(static_cast<std::size_t>(n));
        for (int i = 1; i < static_cast<int>(account.secondMarks.size()); ++i) {
            const double d =
                static_cast<double>(account.secondMarks[static_cast<std::size_t>(i)] -
                                    account.secondMarks[static_cast<std::size_t>(i - 1)]);
            rets.push_back(d);
            sum += d;
        }
        const double mean = sum / static_cast<double>(n);
        double var = 0;
        for (double d : rets) {
            const double x = d - mean;
            var += x * x;
        }
        var /= static_cast<double>(n);
        out.stats.secondMean = mean;
        out.stats.secondStd = std::sqrt(var);
        out.stats.secondSamples = n;
    }

    Sha256 sha;
    addLine(sha, "signal " + cfg.signal);
    addLine(sha, "product " + cfg.product);
    addLine(sha, "latency_ns " + std::to_string(cfg.latencyNs));
    addLine(sha, "qty " + std::to_string(cfg.orderQty));
    addLine(sha, "levels " + std::to_string(cfg.levels));
    addLine(sha, "take_milli " + std::to_string(cfg.takeMilli));
    addLine(sha, "make_milli " + std::to_string(cfg.makeMilli));
    addLine(sha, "maker_bps " + std::to_string(cfg.makerBps));
    addLine(sha, "taker_bps " + std::to_string(cfg.takerBps));
    if (cfg.makerPpm >= 0 || cfg.takerPpm >= 0) {
        addLine(sha, "maker_ppm " + std::to_string(cfg.makerPpm));
        addLine(sha, "taker_ppm " + std::to_string(cfg.takerPpm));
    }
    addLine(sha, "from " + std::to_string(cfg.decisionFrom));
    addLine(sha, "until " + std::to_string(cfg.decisionUntil));
    for (const FillEvent& event : out.stats.events) {
        std::string line = "F ";
        line += std::to_string(event.decisionNs);
        line += " ";
        line += std::to_string(event.arrivalNs);
        line += event.buy ? " B " : " S ";
        line += event.maker ? "M " : "T ";
        line += std::to_string(event.price);
        line += " ";
        line += std::to_string(event.qty);
        line += " ";
        line += std::to_string(event.fee);
        addLine(sha, line);
    }
    addLine(sha, "pnl " + std::to_string(out.stats.pnl));
    addLine(sha, "fees " + std::to_string(out.stats.fees));
    addLine(sha, "base " + std::to_string(out.stats.endBase));
    addLine(sha, "turnover " + std::to_string(out.stats.turnover));
    addLine(sha, "closes " + std::to_string(out.stats.closes));
    addLine(sha, "wins " + std::to_string(out.stats.winningCloses));
    addLine(sha, "gaps " + std::to_string(out.stats.gaps));
    out.stats.digest = hexDigest(sha);
    return out;
}

struct ClockSample {
    std::uint64_t t = 0;
    std::int64_t mid = 0;
    int obi = 0;
    int spread = 0;
};

std::vector<ClockSample> collectSamples(const std::string& path, const BacktestConfig& cfg,
                                        bool* ok, std::string* reason) {
    std::vector<ClockSample> samples;
    FeedController controller(cfg.product);
    FeedParser parser;
    std::string error;
    const bool read = readFeedLog(
        path,
        [&](std::uint64_t now, std::string_view payload) {
            const ParsedEnvelope envelope = parser.parse(payload.data(), payload.size());
            controller.onEnvelope(envelope);
            if (!controller.live() || controller.book().crossed()) {
                return true;
            }
            const auto bid = controller.book().bestBid();
            const auto ask = controller.book().bestAsk();
            if (!bid || !ask) {
                return true;
            }
            ClockSample sample;
            sample.t = now;
            sample.mid = (bid->price + ask->price) / 2;
            sample.obi = obiMilli(controller.book(), cfg.levels);
            sample.spread = spreadMilli(controller.book());
            samples.push_back(sample);
            return true;
        },
        error);
    if (!read) {
        *ok = false;
        *reason = error.empty() ? "log read failed" : error;
        return {};
    }
    if (samples.size() < 4 || samples.front().t == samples.back().t) {
        *ok = false;
        *reason = "sample too short to split";
        return {};
    }
    *ok = true;
    return samples;
}

}  // namespace

std::int64_t feeAtoms(std::int64_t notional, int bps) noexcept {
    if (notional <= 0 || bps <= 0) {
        return 0;
    }
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
    const auto raw = static_cast<__int128>(notional) * static_cast<__int128>(bps);
    const auto fee = static_cast<std::int64_t>((raw + 9999) / 10000);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    return fee;
}

std::int64_t feeAtomsPpm(std::int64_t notional, int ppm) noexcept {
    if (notional <= 0 || ppm <= 0) {
        return 0;
    }
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
    const auto raw = static_cast<__int128>(notional) * static_cast<__int128>(ppm);
    const auto fee = static_cast<std::int64_t>((raw + 999999) / 1000000);
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    return fee;
}

BacktestStats runBacktest(const std::string& path, const BacktestConfig& config) {
    const SignalFn signal = [&](std::uint64_t, const L2Book& book, std::int64_t, std::int64_t) {
        return obiIntent(book, config);
    };
    return execute(path, config, signal).stats;
}

BacktestStats runBacktest(const std::string& path, const BacktestConfig& config,
                          const SignalFn& signal) {
    return execute(path, config, signal).stats;
}

TunedBacktest tuneObi(const std::string& path, BacktestConfig config) {
    TunedBacktest tuned;
    bool ok = false;
    std::string reason;
    const std::vector<ClockSample> samples = collectSamples(path, config, &ok, &reason);
    if (!ok) {
        tuned.reason = reason;
        return tuned;
    }
    const std::uint64_t split = samples.front().t + (samples.back().t - samples.front().t) / 2;
    bool haveTrain = false;
    bool haveOos = false;
    for (const ClockSample& sample : samples) {
        if (sample.t < split) {
            haveTrain = true;
        } else {
            haveOos = true;
        }
    }
    if (!haveTrain || !haveOos) {
        tuned.reason = "split did not leave two sides";
        return tuned;
    }
    static constexpr int kGrid[] = {50, 100, 200, 400, 600};
    std::int64_t bestPnl = std::numeric_limits<std::int64_t>::min();
    int bestTake = kGrid[0];
    bool any = false;
    std::vector<TrainScore> trainScores;
    for (int take : kGrid) {
        BacktestConfig trial = config;
        trial.signal = "obi";
        trial.takeMilli = take;
        trial.makeMilli = take / 2;
        trial.decisionFrom = 0;
        trial.decisionUntil = split;
        const BacktestStats train = runBacktest(path, trial);
        if (!train.ok) {
            continue;
        }
        any = true;
        trainScores.push_back(TrainScore{take, train.pnl});
        if (train.pnl > bestPnl) {
            bestPnl = train.pnl;
            bestTake = take;
        }
    }
    if (!any) {
        tuned.reason = "train window produced no book";
        return tuned;
    }
    config.signal = "obi";
    config.takeMilli = bestTake;
    config.makeMilli = bestTake / 2;
    config.decisionFrom = split;
    config.decisionUntil = UINT64_MAX;
    BacktestStats oos = runBacktest(path, config);
    if (!oos.ok) {
        tuned.reason = oos.reason.empty() ? "out-of-sample run failed" : oos.reason;
        return tuned;
    }
    std::vector<std::uint64_t> gaps;
    gaps.reserve(samples.size());
    for (std::size_t i = 1; i < samples.size(); ++i) {
        gaps.push_back(samples[i].t - samples[i - 1].t);
    }
    std::sort(gaps.begin(), gaps.end());
    tuned.ok = true;
    tuned.takeMilli = bestTake;
    tuned.makeMilli = bestTake / 2;
    tuned.trainPnl = bestPnl;
    tuned.splitNs = split;
    tuned.firstNs = samples.front().t;
    tuned.lastNs = samples.back().t;
    tuned.medianGapNs = gaps.empty() ? 0 : gaps[gaps.size() / 2];
    tuned.liveEvents = static_cast<int>(samples.size());
    tuned.train = std::move(trainScores);
    tuned.oos = std::move(oos);
    return tuned;
}

TunedBacktest tuneLogistic(const std::string& path, BacktestConfig config) {
    TunedBacktest tuned;
    bool ok = false;
    std::string reason;
    const std::vector<ClockSample> samples = collectSamples(path, config, &ok, &reason);
    if (!ok) {
        tuned.reason = reason;
        return tuned;
    }
    const std::uint64_t split = samples.front().t + (samples.back().t - samples.front().t) / 2;
    constexpr int kHorizon = 20;
    std::vector<double> x1;
    std::vector<double> x2;
    std::vector<double> y;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        if (samples[i].t >= split) {
            break;
        }
        if (i + static_cast<std::size_t>(kHorizon) >= samples.size()) {
            break;
        }
        if (samples[i + static_cast<std::size_t>(kHorizon)].t >= split) {
            break;
        }
        x1.push_back(static_cast<double>(samples[i].obi) / 1000.0);
        x2.push_back(static_cast<double>(samples[i].spread) / 1000.0);
        y.push_back(samples[i + static_cast<std::size_t>(kHorizon)].mid > samples[i].mid ? 1.0
                                                                                         : 0.0);
    }
    if (x1.size() < 8) {
        tuned.reason = "not enough train labels for the logistic";
        return tuned;
    }
    double w0 = 0;
    double w1 = 0;
    double w2 = 0;
    constexpr int kSteps = 400;
    constexpr double kLr = 0.05;
    for (int step = 0; step < kSteps; ++step) {
        double g0 = 0;
        double g1 = 0;
        double g2 = 0;
        for (std::size_t i = 0; i < x1.size(); ++i) {
            const double z = w0 + w1 * x1[i] + w2 * x2[i];
            const double p = 1.0 / (1.0 + std::exp(-std::clamp(z, -20.0, 20.0)));
            const double err = p - y[i];
            g0 += err;
            g1 += err * x1[i];
            g2 += err * x2[i];
        }
        const double n = static_cast<double>(x1.size());
        w0 -= kLr * g0 / n;
        w1 -= kLr * g1 / n;
        w2 -= kLr * g2 / n;
    }
    config.signal = "logistic";
    config.takeMilli = 0;
    config.makeMilli = 0;
    config.decisionFrom = split;
    config.decisionUntil = UINT64_MAX;
    const int levels = config.levels;
    const SignalFn signal = [w0, w1, w2, levels](std::uint64_t, const L2Book& book, std::int64_t,
                                                 std::int64_t) {
        const double z = w0 + w1 * (static_cast<double>(obiMilli(book, levels)) / 1000.0) +
                         w2 * (static_cast<double>(spreadMilli(book)) / 1000.0);
        const double p = 1.0 / (1.0 + std::exp(-std::clamp(z, -20.0, 20.0)));
        if (p >= 0.55) {
            return Intent::TakerBuy;
        }
        if (p <= 0.45) {
            return Intent::TakerSell;
        }
        if (p >= 0.52) {
            return Intent::MakerBuy;
        }
        if (p <= 0.48) {
            return Intent::MakerSell;
        }
        return Intent::None;
    };
    BacktestStats oos = runBacktest(path, config, signal);
    if (!oos.ok) {
        tuned.reason = oos.reason.empty() ? "logistic out-of-sample run failed" : oos.reason;
        return tuned;
    }
    tuned.ok = true;
    tuned.splitNs = split;
    tuned.firstNs = samples.front().t;
    tuned.lastNs = samples.back().t;
    tuned.liveEvents = static_cast<int>(samples.size());
    tuned.oos = std::move(oos);
    return tuned;
}

}  // namespace ledgerline
