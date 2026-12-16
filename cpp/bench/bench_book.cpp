#include "lob/engine.hpp"
#include "lob/order_book.hpp"
#include "map_order_book.hpp"
#include "perf_counters.hpp"
#include "timing.hpp"
#include "workload.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace lob;

namespace {
struct TradeCounter {
  std::uint64_t trades = 0;
  void onTrade(const Trade &) noexcept { ++trades; }
};

template <typename Book>
ExecutionReport apply(Book &book, const sim::Op &op, std::vector<OrderId> &ids,
                      std::size_t i) {
  if (op.kind == sim::Op::Kind::Submit) {
    const ExecutionReport r = book.submit(op.order);
    ids[i] = r.id;
    return r;
  }
  if (op.kind == sim::Op::Kind::Cancel)
    return book.cancel(ids[op.target], op.order.trader);
  return book.modify(ids[op.target], op.order.trader, op.newPrice,
                     op.newQuantity);
}

double seconds(std::chrono::steady_clock::time_point since) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - since)
      .count();
}

template <typename MakeBook>
void replay(const char *name, MakeBook makeBook,
            const std::vector<sim::Op> &ops, int rounds) {
  std::vector<OrderId> ids(ops.size());
  double best = 1e9;
  std::uint64_t trades = 0;
  for (int round = 0; round < rounds; ++round) {
    auto book = makeBook();
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < ops.size(); ++i)
      bench::doNotOptimize(apply(*book, ops[i], ids, i));
    best = std::min(best, seconds(start));
    trades = book->listener().trades;
  }
  std::printf("%-12s %6.1f ns/op  %6.2f M ops/s  (%llu trades)\n", name,
              best * 1e9 / static_cast<double>(ops.size()),
              static_cast<double>(ops.size()) / best / 1e6,
              static_cast<unsigned long long>(trades));

  std::vector<std::uint64_t> byKind[3];
  auto book = makeBook();
  for (std::size_t i = 0; i < ops.size(); ++i) {
    const std::uint64_t t0 = bench::nowFenced();
    bench::doNotOptimize(apply(*book, ops[i], ids, i));
    byKind[static_cast<int>(ops[i].kind)].push_back(bench::nowFenced() - t0);
  }
  const std::uint64_t overhead = bench::timerOverhead();
  const char *kinds[] = {"submit", "cancel", "modify"};
  for (int k = 0; k < 3; ++k)
    bench::printLatencyRow(std::string("  ") + kinds[k],
                           bench::summarize(byKind[k], overhead));
}

using Book = OrderBook<TradeCounter>;

struct ClassResult {
  bench::Histogram hist;
  bench::PerfCounts perf;
  std::uint64_t trades = 0;
  std::size_t ops = 0;
};

template <typename Prepare, typename Op>
ClassResult measure(std::size_t n, std::size_t batch, std::uint64_t overhead,
                    bench::PerfCounters &pc, Book &book, Prepare prepare,
                    Op op) {
  ClassResult r;
  std::vector<std::uint64_t> ticks(batch);
  const std::uint64_t trades0 = book.listener().trades;
  pc.reset();
  for (std::size_t base = 0; base < n; base += batch) {
    const std::size_t m = std::min(batch, n - base);
    prepare(base, m);
    pc.start();
    for (std::size_t i = 0; i < m; ++i) {
      const std::uint64_t t0 = bench::nowFenced();
      const ExecutionReport rep = op(base + i);
      ticks[i] = bench::nowFenced() - t0;
      bench::doNotOptimize(rep);
    }
    pc.stop();
    for (std::size_t i = 0; i < m; ++i)
      r.hist.record(ticks[i] > overhead ? ticks[i] - overhead : 0);
  }
  r.perf = pc.read();
  r.trades = book.listener().trades - trades0;
  r.ops = n;
  return r;
}

void report(const char *name, const ClassResult &r, bench::PerfCounters &pc,
            std::FILE *dist) {
  std::printf("%-8s %9zu %8.1f %8.1f %8.1f %10.1f", name, r.ops,
              bench::toNs(r.hist.percentile(0.50)),
              bench::toNs(r.hist.percentile(0.99)),
              bench::toNs(r.hist.percentile(0.999)),
              bench::toNs(r.hist.max()));
  std::printf("  %5.2f fills/op\n",
              static_cast<double>(r.trades) / static_cast<double>(r.ops));
  if (pc.available()) {
    const double n = static_cast<double>(r.ops);
    std::printf("         perf/op: %.0f cycles, %.0f instr, %.3f branch-miss, "
                "%.3f cache-miss\n",
                static_cast<double>(r.perf.cycles) / n,
                static_cast<double>(r.perf.instructions) / n,
                static_cast<double>(r.perf.branchMisses) / n,
                static_cast<double>(r.perf.cacheMisses) / n);
  } else {
    std::printf("         perf unavailable (%s)\n", pc.reason().c_str());
  }
  if (dist)
    bench::printDistribution(dist, name, r.hist);
}

void opClasses(const std::vector<sim::Op> &ops, std::size_t warmOps,
               std::size_t n, int cpu, std::FILE *dist) {
  auto book = std::make_unique<Book>(1u << 21);
  std::vector<OrderId> ids(ops.size());
  for (std::size_t i = 0; i < std::min(ops.size(), warmOps); ++i)
    apply(*book, ops[i], ids, i);

  const std::size_t resting = book->orderCount();
  bench::PerfCounters pc;
  const std::uint64_t overhead = bench::timerOverhead();
  std::mt19937_64 rng(7);
  std::uniform_int_distribution<TraderId> trader(1, 1000);
  std::uniform_int_distribution<Qty> quantity(1, 100);
  std::uniform_int_distribution<int> depth(0, 5);
  constexpr TraderId kTaker = 5000, kMaker = 6000;
  constexpr std::size_t kBatch = 1024;

  std::vector<OrderRequest> req;
  std::vector<OrderId> placed;
  std::vector<std::uint32_t> order;
  std::vector<OrderRequest> refill;

  auto rest = [&](std::size_t count) {
    req.assign(count, {});
    placed.assign(count, kInvalidOrderId);
    return measure(
        count, kBatch, overhead, pc, *book,
        [&](std::size_t base, std::size_t m) {
          for (std::size_t i = base; i < base + m; ++i) {
            const bool buy = rng() & 1;
            const Price touch = buy ? *book->bestBid() : *book->bestAsk();
            req[i] = {trader(rng),
                      buy ? Side::Buy : Side::Sell,
                      OrderType::Limit,
                      TimeInForce::GTC,
                      touch + (buy ? -depth(rng) : depth(rng)),
                      quantity(rng)};
          }
        },
        [&](std::size_t i) {
          const ExecutionReport r = book->submit(req[i]);
          placed[i] = r.id;
          return r;
        });
  };

  auto cancel = [&](std::size_t count) {
    order.resize(count);
    for (std::size_t i = 0; i < count; ++i)
      order[i] = static_cast<std::uint32_t>(count - 1 - i);
    for (std::size_t i = 0; i < count; i += 64)
      std::shuffle(order.begin() + i,
                   order.begin() + std::min(count, i + 64), rng);
    return measure(
        count, kBatch, overhead, pc, *book, [](std::size_t, std::size_t) {},
        [&](std::size_t i) {
          return book->cancel(placed[order[i]], req[order[i]].trader);
        });
  };

  auto match = [&](std::size_t count) {
    req.assign(count, {});
    refill.assign(count, {});
    return measure(
        count, kBatch, overhead, pc, *book,
        [&](std::size_t base, std::size_t m) {
          for (std::size_t i = base; i < base + m; ++i) {
            const bool buy = rng() & 1;
            const Price touch = buy ? *book->bestAsk() : *book->bestBid();
            const Qty q = quantity(rng);
            req[i] = {kTaker,
                      buy ? Side::Buy : Side::Sell,
                      OrderType::Limit,
                      TimeInForce::IOC,
                      touch + (buy ? 2 : -2),
                      q};
            refill[i] = {kMaker,
                         buy ? Side::Sell : Side::Buy,
                         OrderType::Limit,
                         TimeInForce::GTC,
                         touch,
                         q};
            book->submit(refill[i]);
          }
        },
        [&](std::size_t i) { return book->submit(req[i]); });
  };

  for (int pass = 0; pass < 2; ++pass) {
    const bool warm = pass == 0;
    const std::size_t count = warm ? n / 10 : n;
    ClassResult a = rest(count);
    ClassResult b = cancel(count);
    ClassResult c = match(count);
    if (warm)
      continue;
    std::printf("\nper-operation latency, core %d, %zu ops/class after %zu "
                "warmup (ns)\n"
                "timed: one call to book.submit()/cancel() on a warm book "
                "(%zu resting orders), TSC lfence-bracketed,\n"
                "       timer overhead (%.1f ns) subtracted; setup and "
                "histogram recording are outside the bracket\n"
                "rest = passive GTC limit behind or at touch, no match | "
                "cancel = newest-first resting order, shuffled in blocks of 64 | match = IOC limit crossing "
                "the touch\n",
                cpu, count, n / 10, resting, bench::toNs(overhead));
    std::printf("%-8s %9s %8s %8s %8s %10s\n", "class", "count", "p50", "p99",
                "p99.9", "max");
    report("rest", a, pc, dist);
    report("cancel", b, pc, dist);
    report("match", c, pc, dist);
  }
}

}

int main(int argc, char **argv) {
  sim::WorkloadConfig cfg;
  cfg.ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 4'000'000;
  const int cpu = argc > 2 ? std::atoi(argv[2]) : 2;
  std::FILE *dist = argc > 3 ? std::fopen(argv[3], "w") : nullptr;
  pinThisThread(cpu);
  const std::vector<sim::Op> ops = sim::generateWorkload(cfg);

  std::printf("mixed replay of %zu ops, core %d (latency in ns; each op timed "
              "alone, TSC lfence-bracketed, overhead subtracted)\n",
              ops.size(), cpu);
  bench::printLatencyHeader("");
  replay(
      "lob", [] { return std::make_unique<OrderBook<TradeCounter>>(1u << 21); },
      ops, 5);
  replay(
      "std::map",
      [] { return std::make_unique<ref::MapOrderBook<TradeCounter>>(); }, ops,
      3);

  opClasses(ops, 500'000, 1'000'000, cpu, dist);
  if (dist)
    std::fclose(dist);

  {
    constexpr std::size_t n = 1'000'000;
    auto book = std::make_unique<OrderBook<>>(n);
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < n; ++i)
      bench::doNotOptimize(
          book->submit({1, Side::Buy, OrderType::Limit, TimeInForce::GTC,
                        static_cast<Price>(100 + i), 10}));
    std::printf("\nGo scenario Resting:  %6.1f ns/op\n",
                seconds(start) * 1e9 / n);
  }
  {
    constexpr std::size_t n = 10'000'000;
    auto book = std::make_unique<OrderBook<>>(1024);
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < n; ++i) {
      bench::doNotOptimize(book->submit(
          {1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 100, 10}));
      bench::doNotOptimize(book->submit(
          {2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 10}));
    }
    std::printf("Go scenario Crossing: %6.1f ns/op (2 submits + 1 trade)\n",
                seconds(start) * 1e9 / n);
  }
}
