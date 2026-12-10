#include "ledgerline/backtest.hpp"
#include "ledgerline/scaled_decimal.hpp"

#include <cmath>
#include <fstream>
#include <iostream>
#include <string>

namespace {

void usage() {
    std::cerr << "usage: ledgerline-backtest --replay PATH [--product BTC-USD]\n"
                 "                           [--latency-ns N] [--qty 0.0001] [--levels 1]\n"
                 "                           [--maker-bps 50] [--taker-bps 90]\n"
                 "                           [--csv PATH] [--logistic]\n";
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

void printRun(const char* title, const ledgerline::BacktestStats& stats) {
    std::cout << title << '\n';
    std::cout << "  ok " << (stats.ok ? 1 : 0) << '\n';
    if (!stats.ok) {
        std::cout << "  reason " << stats.reason << '\n';
        return;
    }
    std::cout << "  pnl_atoms " << stats.pnl << '\n';
    std::cout << "  pnl_quote " << ledgerline::formatScaled(stats.pnl) << '\n';
    std::cout << "  fees_atoms " << stats.fees << '\n';
    std::cout << "  fees_quote " << ledgerline::formatScaled(stats.fees) << '\n';
    std::cout << "  turnover_atoms " << stats.turnover << '\n';
    std::cout << "  turnover_quote " << ledgerline::formatScaled(stats.turnover) << '\n';
    std::cout << "  fills " << stats.fills << " maker " << stats.makerFills << " taker "
              << stats.takerFills << '\n';
    std::cout << "  closes " << stats.closes << " wins " << stats.winningCloses << '\n';
    std::cout << "  end_base " << ledgerline::formatScaled(stats.endBase) << '\n';
    std::cout << "  end_mid " << ledgerline::formatScaled(stats.endMid) << '\n';
    std::cout << "  gaps " << stats.gaps << '\n';
    std::cout << "  records " << stats.liveEvents << '\n';
    std::cout << "  window_events " << stats.windowEvents << '\n';
    std::cout << "  first_ns " << stats.firstNs << " last_ns " << stats.lastNs << '\n';
    std::cout << "  second_samples " << stats.secondSamples << '\n';
    std::cout << "  second_mean_atoms " << stats.secondMean << '\n';
    std::cout << "  second_std_atoms " << stats.secondStd << '\n';
    if (stats.secondSamples > 1 && stats.secondStd > 0) {
        const double ratio = stats.secondMean / stats.secondStd;
        const double t = ratio * std::sqrt(static_cast<double>(stats.secondSamples));
        std::cout << "  second_mean_over_std " << ratio << '\n';
        std::cout << "  second_t " << t << '\n';
    }
    std::cout << "  digest " << stats.digest << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    std::string replay;
    std::string csv;
    ledgerline::BacktestConfig config;
    bool logistic = false;

    for (int i = 1; i < argc; ++i) {
        std::string value;
        if (argValue(argc, argv, i, "--replay", value)) {
            replay = value;
        } else if (argValue(argc, argv, i, "--product", value)) {
            config.product = value;
        } else if (argValue(argc, argv, i, "--latency-ns", value)) {
            config.latencyNs = std::stoull(value);
        } else if (argValue(argc, argv, i, "--qty", value)) {
            if (!ledgerline::parseScaled(value, config.orderQty) || config.orderQty <= 0) {
                usage();
                return 2;
            }
        } else if (argValue(argc, argv, i, "--levels", value)) {
            config.levels = std::stoi(value);
        } else if (argValue(argc, argv, i, "--maker-bps", value)) {
            config.makerBps = std::stoi(value);
        } else if (argValue(argc, argv, i, "--taker-bps", value)) {
            config.takerBps = std::stoi(value);
        } else if (argValue(argc, argv, i, "--csv", value)) {
            csv = value;
        } else if (std::string(argv[i]) == "--logistic") {
            logistic = true;
        } else if (std::string(argv[i]) == "--help") {
            usage();
            return 0;
        } else {
            usage();
            return 2;
        }
    }
    if (replay.empty()) {
        usage();
        return 2;
    }

    const ledgerline::TunedBacktest tuned = ledgerline::tuneObi(replay, config);
    if (!tuned.ok) {
        std::cerr << "tune failed: " << tuned.reason << '\n';
        return 1;
    }
    std::cout << "signal obi\n";
    std::cout << "take_milli " << tuned.takeMilli << '\n';
    std::cout << "make_milli " << tuned.makeMilli << '\n';
    std::cout << "split_ns " << tuned.splitNs << '\n';
    std::cout << "train_pnl_atoms " << tuned.trainPnl << '\n';
    std::cout << "train_pnl_quote " << ledgerline::formatScaled(tuned.trainPnl) << '\n';
    std::cout << "capture_first_ns " << tuned.firstNs << '\n';
    std::cout << "capture_last_ns " << tuned.lastNs << '\n';
    std::cout << "capture_live_events " << tuned.liveEvents << '\n';
    std::cout << "median_gap_ns " << tuned.medianGapNs << '\n';
    for (const ledgerline::TrainScore& score : tuned.train) {
        std::cout << "train_grid " << score.takeMilli << " " << score.pnl << '\n';
    }
    std::cout << "latency_ns " << config.latencyNs << '\n';
    std::cout << "maker_bps " << config.makerBps << " taker_bps " << config.takerBps << '\n';
    printRun("oos", tuned.oos);

    if (!csv.empty()) {
        std::ofstream out(csv);
        if (!out) {
            std::cerr << "cannot write " << csv << '\n';
            return 1;
        }
        out << "latency_ns,pnl_atoms,fees_atoms,turnover_atoms,fills,closes,wins,maker_fills,taker_"
               "fills,"
               "digest\n";
        const std::uint64_t sweep[] = {0,          20'000,      1'000'000,
                                       10'000'000, 100'000'000, 1'000'000'000};
        for (std::uint64_t latency : sweep) {
            ledgerline::BacktestConfig trial = config;
            trial.signal = "obi";
            trial.latencyNs = latency;
            trial.takeMilli = tuned.takeMilli;
            trial.makeMilli = tuned.makeMilli;
            trial.decisionFrom = tuned.splitNs;
            trial.decisionUntil = UINT64_MAX;
            const ledgerline::BacktestStats row = ledgerline::runBacktest(replay, trial);
            if (!row.ok) {
                std::cerr << "sweep failed at " << latency << ": " << row.reason << '\n';
                return 1;
            }
            out << latency << ',' << row.pnl << ',' << row.fees << ',' << row.turnover << ','
                << row.fills << ',' << row.closes << ',' << row.winningCloses << ','
                << row.makerFills << ',' << row.takerFills << ',' << row.digest << '\n';
            std::cout << "sweep " << latency << " pnl_atoms " << row.pnl << " fills " << row.fills
                      << '\n';
        }
    }

    if (logistic) {
        const ledgerline::TunedBacktest learned = ledgerline::tuneLogistic(replay, config);
        if (!learned.ok) {
            std::cout << "logistic_ok 0\n";
            std::cout << "logistic_reason " << learned.reason << '\n';
        } else {
            printRun("logistic_oos", learned.oos);
        }
    }
    return 0;
}
