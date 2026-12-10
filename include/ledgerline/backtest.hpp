#pragma once

#include "ledgerline/l2_book.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ledgerline {

// US spot Intro tier on Coinbase Advanced, as published for the schedule that
// took effect 16 September 2026: 0.50% maker, 0.90% taker. One basis point is
// 0.01%, so those rates are 50 and 90. Other jurisdictions and the stablecoin
// schedule are different. This is the tier with no volume and no USDC balance.
// https://www.coinbase.com/advanced-vip
// https://www.coinbase.com/blog/were-lowering-fees-for-many-active-traders-on-coinbase-advanced
// https://help.coinbase.com/en/coinbase/trading-and-funding/advanced-trade/advanced-trade-fees
inline constexpr int kIntroMakerBps = 50;
inline constexpr int kIntroTakerBps = 90;

// Quote-atom fee on a positive notional. Rounded away from zero so the drag
// is not understated. 1 quote atom is 1e-8 of the quote currency.
[[nodiscard]] std::int64_t feeAtoms(std::int64_t notional, int bps) noexcept;

// Parts per million of notional. 0.5000% is 5000. 0.0225% is 225.
// Rounded away from zero, same as feeAtoms. 1 ppm = 0.0001%.
[[nodiscard]] std::int64_t feeAtomsPpm(std::int64_t notional, int ppm) noexcept;

enum class Intent : std::uint8_t { None, TakerBuy, TakerSell, MakerBuy, MakerSell };

struct BacktestConfig {
    std::string product{"BTC-USD"};
    std::string signal{"obi"};
    // One-way order-to-exchange delay. The decision sees the book at send
    // time. The fill is against the book at send time + latencyNs.
    std::uint64_t latencyNs{10'000'000};
    std::int64_t orderQty{10'000};  // 0.0001 of the base asset
    int levels{1};
    int takeMilli{200};  // |OBI| >= this/1000 crosses the spread
    int makeMilli{100};  // |OBI| >= this/1000 rests at the touch
    int makerBps{kIntroMakerBps};
    int takerBps{kIntroTakerBps};
    // When either is >= 0, that side's fee is ppm instead of bps.
    // -1 keeps the basis-point rate. 0 is a real zero fee.
    int makerPpm{-1};
    int takerPpm{-1};
    // Decisions with recv_ns in [decisionFrom, decisionUntil). The book is
    // still built from every earlier record.
    std::uint64_t decisionFrom{0};
    std::uint64_t decisionUntil{UINT64_MAX};
};

struct FillEvent {
    std::uint64_t decisionNs = 0;
    std::uint64_t arrivalNs = 0;
    bool buy = false;
    bool maker = false;
    std::int64_t price = 0;
    std::int64_t qty = 0;
    std::int64_t fee = 0;
};

struct BacktestStats {
    bool ok = false;
    std::string reason;
    std::string digest;
    std::int64_t pnl = 0;
    std::int64_t fees = 0;
    std::int64_t turnover = 0;
    std::int64_t endBase = 0;
    std::int64_t flatBase = 0;
    std::int64_t endMid = 0;
    int fills = 0;
    int makerFills = 0;
    int takerFills = 0;
    int closes = 0;
    int winningCloses = 0;
    std::uint64_t gaps = 0;
    std::uint64_t firstNs = 0;
    std::uint64_t lastNs = 0;
    int liveEvents = 0;
    int windowEvents = 0;
    // Mean and sample stdev of mark-to-market changes between live seconds.
    // Display only. Not part of the digest. Not annualized.
    double secondMean = 0;
    double secondStd = 0;
    int secondSamples = 0;
    std::vector<FillEvent> events;
};

// Called only with the book built from records whose receive time is <= now.
using SignalFn = std::function<Intent(std::uint64_t now, const L2Book& book, std::int64_t base,
                                      std::int64_t flatBase)>;

[[nodiscard]] BacktestStats runBacktest(const std::string& path, const BacktestConfig& config);

[[nodiscard]] BacktestStats runBacktest(const std::string& path, const BacktestConfig& config,
                                        const SignalFn& signal);

struct TrainScore {
    int takeMilli = 0;
    std::int64_t pnl = 0;
};

struct TunedBacktest {
    bool ok = false;
    std::string reason;
    int takeMilli = 0;
    int makeMilli = 0;
    std::int64_t trainPnl = 0;
    std::uint64_t splitNs = 0;
    std::uint64_t firstNs = 0;
    std::uint64_t lastNs = 0;
    std::uint64_t medianGapNs = 0;
    int liveEvents = 0;
    std::vector<TrainScore> train;
    // Held-out run. Its digest covers the frozen thresholds, the split, the
    // train pnl, and every out-of-sample fill.
    BacktestStats oos;
};

// Thresholds are chosen on the first half of the capture by receive time.
// Ties keep the earlier entry in the pre-specified grid. The held-out half
// is not an input to that choice.
[[nodiscard]] TunedBacktest tuneObi(const std::string& path, BacktestConfig config);

// Logistic regression on (OBI, spread), fit only on the train half. Labels
// are the sign of the mid h events later, and those labels stop before the
// split. Inference uses the current book only.
[[nodiscard]] TunedBacktest tuneLogistic(const std::string& path, BacktestConfig config);

}  // namespace ledgerline
