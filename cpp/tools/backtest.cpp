// backtest: runs one strategy on one symbol of an uncompressed NASDAQ
// TotalView-ITCH 5.0 file through bt::Backtest (include/bt/) and prints
// P&L, fill rate, inventory and mark-outs. A simulation with simplified
// fills; see the README and docs/BACKTESTER_LEARNING.md for what it leaves
// out.

#include "bt/backtest.hpp"
#include "bt/strategies.hpp"
#include "itch/mapped_file.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

namespace {

void usage() {
  std::fprintf(
      stderr,
      "usage: backtest <file> --symbol SYM [--strategy mm|obi]\n"
      "                [--latency-us L] [--start HH:MM] [--end HH:MM]\n"
      "                [--qty Q] [--max-pos P] [--half-spread T] [--skew T]\n"
      "                [--threshold X] [--fills out.csv] [--capacity N]\n"
      "  --strategy     mm: fixed-spread market maker with inventory skew\n"
      "                 obi: order-book imbalance (default mm)\n"
      "  --latency-us   decision-to-exchange latency (default 50)\n"
      "  --start/--end  quoting window, exchange time (default 09:35-15:55)\n"
      "  --qty          order size in shares (default 100)\n"
      "  --max-pos      stop adding beyond this many shares (default 500)\n"
      "  --half-spread  mm: ticks from the reservation price (default 0.5)\n"
      "  --skew         mm: ticks of shift per lot held (default 0.5)\n"
      "  --threshold    obi: imbalance needed to quote (default 0.6)\n"
      "  --fills        write every fill and the position after it as CSV\n"
      "  --capacity     max live orders in the symbol's book (default "
      "1048576)\n");
}

bt::Ts hhmm(const char *s) {
  int h = 0, m = 0;
  if (std::sscanf(s, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 ||
      m > 59) {
    std::fprintf(stderr, "bad time %s (want HH:MM)\n", s);
    std::exit(1);
  }
  return (bt::Ts(h) * 3600 + bt::Ts(m) * 60) * 1'000'000'000;
}

// Finds the stock locate for a symbol from the Stock Directory ('R')
// messages, which all come before the market opens.
struct FindLocate {
  std::string want; // space-padded to 8
  std::uint16_t locate = 0;
  void onStockDirectory(const itch::StockDirectory &m) {
    if (std::memcmp(m.stock, want.data(), 8) == 0)
      locate = m.h.locate;
  }
};

double dollars(std::int64_t itchUnits) { return itchUnits / 1e4; }

} // namespace

int main(int argc, char **argv) {
  const char *path = nullptr, *fillsPath = nullptr;
  std::string symbol, strategyName = "mm";
  bt::Config cfg;
  cfg.latencyNs = 50'000;
  cfg.start = hhmm("09:35");
  cfg.end = hhmm("15:55");
  cfg.markouts = {1'000'000,      10'000'000,     100'000'000,
                  1'000'000'000,  10'000'000'000, 60'000'000'000};
  bt::MarketMaker mm;
  bt::Imbalance obi;
  std::uint32_t capacity = 1u << 20;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&]() -> const char * {
      if (i + 1 >= argc) {
        usage();
        std::exit(1);
      }
      return argv[++i];
    };
    if (a == "--symbol")
      symbol = value();
    else if (a == "--strategy")
      strategyName = value();
    else if (a == "--latency-us")
      cfg.latencyNs = static_cast<bt::Ts>(std::atof(value()) * 1000);
    else if (a == "--start")
      cfg.start = hhmm(value());
    else if (a == "--end")
      cfg.end = hhmm(value());
    else if (a == "--qty")
      mm.lot = obi.lot = std::atoll(value());
    else if (a == "--max-pos")
      mm.maxPosition = obi.maxPosition = std::atoll(value());
    else if (a == "--half-spread")
      mm.halfSpreadTicks = std::atof(value());
    else if (a == "--skew")
      mm.skewTicks = std::atof(value());
    else if (a == "--threshold")
      obi.threshold = std::atof(value());
    else if (a == "--fills")
      fillsPath = value();
    else if (a == "--capacity")
      capacity = static_cast<std::uint32_t>(std::strtoul(value(), nullptr, 10));
    else if (a == "-h" || a == "--help") {
      usage();
      return 0;
    } else if (!path && a[0] != '-')
      path = argv[i];
    else {
      usage();
      return 1;
    }
  }
  if (!path || symbol.empty() || symbol.size() > 8 ||
      (strategyName != "mm" && strategyName != "obi") || mm.lot <= 0 ||
      capacity == 0) {
    usage();
    return 1;
  }
  bt::Strategy &strategy =
      strategyName == "mm" ? static_cast<bt::Strategy &>(mm) : obi;

  itch::Mapped file;
  if (!itch::mapFile(path, file))
    return 1;
  if (itch::isGzip(file)) {
    std::fprintf(stderr, "%s is gzip-compressed; gunzip -k it first\n", path);
    return 2;
  }

  FindLocate find{symbol + std::string(8 - symbol.size(), ' ')};
  {
    itch::Reader r(file.data, file.size);
    while (!find.locate && r.next(find)) {
    }
  }
  if (!find.locate) {
    std::fprintf(stderr, "symbol %s not in the stock directory\n",
                 symbol.c_str());
    return 1;
  }
  cfg.locate = find.locate;

  itch::Plan plan; // one book: only this symbol is rebuilt
  plan.capacity[cfg.locate] = capacity;
  plan.maxLiveOrders = capacity;
  auto run = std::make_unique<bt::Backtest>(plan, strategy, cfg);
  itch::Reader r(file.data, file.size);
  r.run(*run);
  if (r.error() != itch::Error::None) {
    std::fprintf(stderr, "parse error after %zu messages at byte %zu: %s\n",
                 r.count(), r.offset(), itch::describe(r.error()));
    return 1;
  }
  const itch::Stats &bs = run->book().stats();
  if (bs.rejected || bs.unknownRef || bs.duplicateRef || bs.overfill) {
    std::fprintf(stderr,
                 "book anomalies: rejected %llu unknown %llu duplicate %llu "
                 "overfill %llu (raise --capacity if rejected > 0)\n",
                 static_cast<unsigned long long>(bs.rejected),
                 static_cast<unsigned long long>(bs.unknownRef),
                 static_cast<unsigned long long>(bs.duplicateRef),
                 static_cast<unsigned long long>(bs.overfill));
    return 1;
  }
  const bt::Results &res = run->results();

  std::printf("SIMULATION on recorded data, simplified fills; not live "
              "trading results.\n\n");
  std::printf("file %s, %zu messages\n", path, r.count());
  std::printf("symbol %s (locate %u), strategy %s, latency %.1f us, "
              "window %02llu:%02llu-%02llu:%02llu\n",
              symbol.c_str(), cfg.locate, strategyName.c_str(),
              cfg.latencyNs / 1e3,
              static_cast<unsigned long long>(cfg.start / 3600'000'000'000),
              static_cast<unsigned long long>(cfg.start / 60'000'000'000 % 60),
              static_cast<unsigned long long>(cfg.end / 3600'000'000'000),
              static_cast<unsigned long long>(cfg.end / 60'000'000'000 % 60));
  if (strategyName == "mm")
    std::printf("mm: half-spread %.2f ticks, skew %.2f ticks/lot, ",
                mm.halfSpreadTicks, mm.skewTicks);
  else
    std::printf("obi: threshold %.2f, ", obi.threshold);
  std::printf("lot %lld, max position %lld\n\n",
              static_cast<long long>(mm.lot),
              static_cast<long long>(mm.maxPosition));

  std::printf("symbol executed shares (displayed, whole day): %llu\n",
              static_cast<unsigned long long>(bs.executedShares));
  std::printf("strategy calls: %llu\n",
              static_cast<unsigned long long>(res.strategyCalls));
  std::printf("orders: sent %llu, accepted %llu, rejected post-only %llu, "
              "with a fill %llu (%.2f%% of accepted); cancels sent %llu\n",
              static_cast<unsigned long long>(res.ordersSent),
              static_cast<unsigned long long>(res.ordersAccepted),
              static_cast<unsigned long long>(res.ordersRejected),
              static_cast<unsigned long long>(res.ordersFilled),
              res.ordersAccepted ? 100.0 * res.ordersFilled / res.ordersAccepted
                                 : 0.0,
              static_cast<unsigned long long>(res.cancelsSent));
  std::printf("shares: accepted %lld, filled %lld (fill rate %.2f%%), "
              "%zu fills\n",
              static_cast<long long>(res.sharesAccepted),
              static_cast<long long>(res.sharesFilled),
              res.sharesAccepted ? 100.0 * res.sharesFilled / res.sharesAccepted
                                 : 0.0,
              res.fills.size());
  std::printf("fifo check: %llu executions behind our order while the data "
              "still had orders ahead of it\n",
              static_cast<unsigned long long>(res.fifoViolations));

  // Time-weighted mean |position| over the quoting window.
  double absTime = 0;
  bt::Ts prevTs = cfg.start;
  bt::Qty prevPos = 0;
  for (std::size_t i = 0; i < res.fills.size(); ++i) {
    const bt::Ts t = std::min(res.fills[i].ts, cfg.end);
    absTime += std::llabs(prevPos) * double(t - std::min(prevTs, t));
    prevTs = std::max(prevTs, t);
    prevPos = res.positionAfterFill[i];
  }
  absTime += std::llabs(prevPos) * double(cfg.end - std::min(prevTs, cfg.end));
  std::printf("inventory: max long %lld, max short %lld, final %lld, "
              "time-weighted mean |position| %.1f shares\n\n",
              static_cast<long long>(res.maxLong),
              static_cast<long long>(res.maxShort),
              static_cast<long long>(res.position),
              absTime / double(cfg.end - cfg.start));

  std::printf("P&L (gross: no fees, rebates or borrow):\n");
  std::printf("  marked at last mid      $%.2f\n", dollars(res.pnlAtMid()));
  std::printf("  closed at last bid/ask  $%.2f\n", dollars(res.pnlAtTouch()));
  if (res.sharesFilled)
    std::printf("  per filled share        %.4f cents (at mid)\n",
                100.0 * dollars(res.pnlAtMid()) / res.sharesFilled);

  std::printf("\nmark-out, cents per share (+ = fill was good for us):\n");
  const char *names[] = {"0 (mid at fill)", "1 ms", "10 ms", "100 ms",
                         "1 s",             "10 s", "60 s"};
  for (std::size_t h = 0; h < res.markoutSum.size(); ++h) {
    if (!res.markoutShares[h])
      continue;
    std::printf("  %-16s %8.4f   (%lld shares)\n",
                h < std::size(names) ? names[h] : "?",
                100.0 * dollars(res.markoutSum[h]) / 2 /
                    double(res.markoutShares[h]),
                static_cast<long long>(res.markoutShares[h]));
  }

  if (fillsPath) {
    std::FILE *f = std::fopen(fillsPath, "w");
    if (!f) {
      std::fprintf(stderr, "cannot write %s\n", fillsPath);
      return 1;
    }
    std::fprintf(f, "ts_ns,order,side,price,qty,position\n");
    for (std::size_t i = 0; i < res.fills.size(); ++i) {
      const bt::Fill &x = res.fills[i];
      std::fprintf(f, "%llu,%llu,%c,%.4f,%lld,%lld\n",
                   static_cast<unsigned long long>(x.ts),
                   static_cast<unsigned long long>(x.order),
                   x.side == bt::Side::Buy ? 'B' : 'S', x.price / 1e4,
                   static_cast<long long>(x.qty),
                   static_cast<long long>(res.positionAfterFill[i]));
    }
    std::fclose(f);
    std::printf("\nfills written to %s\n", fillsPath);
  }
}
