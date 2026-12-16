#include "lob/engine.hpp"
#include "lob/order_book.hpp"
#include "timing.hpp"
#include "replay.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace lob;

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: bench_replay <capture.txt> [core=2] [dist]\n");
    return 1;
  }
  const int cpu = argc > 2 ? std::atoi(argv[2]) : 2;
  std::FILE *dist = argc > 3 ? std::fopen(argv[3], "w") : nullptr;
  pinThisThread(cpu);

  std::ifstream file(argv[1]);
  if (!file) {
    std::fprintf(stderr, "cannot open %s\n", argv[1]);
    return 1;
  }
  const sim::Replay rp = sim::loadReplay(file);
  const std::uint64_t overhead = bench::timerOverhead();
  std::vector<OrderId> ids(rp.ops.size());

  double best = 1e9;
  for (int round = 0; round < 5; ++round) {
    auto book = std::make_unique<OrderBook<>>(1u << 20);
    for (std::size_t i = 0; i < rp.warm; ++i)
      apply(*book, rp.ops[i], ids, i);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = rp.warm; i < rp.ops.size(); ++i)
      bench::doNotOptimize(apply(*book, rp.ops[i], ids, i));
    best = std::min(
        best, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                  .count());
  }

  bench::Histogram add, cancel, match;
  std::size_t nAdd = 0, nCancel = 0, nMatch = 0;
  for (int round = 0; round < 20; ++round) {
    auto book = std::make_unique<OrderBook<>>(1u << 20);
    for (std::size_t i = 0; i < rp.warm; ++i)
      apply(*book, rp.ops[i], ids, i);
    const bool last = round == 19;
    for (std::size_t i = rp.warm; i < rp.ops.size(); ++i) {
      const sim::Op &op = rp.ops[i];
      const std::uint64_t t0 = bench::nowFenced();
      const ExecutionReport r = apply(*book, op, ids, i);
      const std::uint64_t dt = bench::nowFenced() - t0;
      bench::doNotOptimize(r);
      if (!last)
        continue;
      const std::uint64_t v = dt > overhead ? dt - overhead : 0;
      if (op.kind == sim::Op::Kind::Cancel)
        cancel.record(v), ++nCancel;
      else if (op.order.tif == TimeInForce::IOC)
        match.record(v), ++nMatch;
      else
        add.record(v), ++nAdd;
    }
  }

  const std::size_t n = rp.ops.size() - rp.warm;
  std::printf("replay %s: %zu snapshot orders, %zu level updates, %zu trades\n"
              "%zu timed ops, core %d: %.1f ns/op, %.2f M ops/s\n"
              "timed: one book call, TSC lfence-bracketed, overhead %.1f ns "
              "subtracted, last of 20 passes recorded\n",
              argv[1], rp.warm, rp.levels, rp.trades, n, cpu,
              best * 1e9 / static_cast<double>(n),
              static_cast<double>(n) / best / 1e6, bench::toNs(overhead));
  std::printf("%-8s %9s %8s %8s %8s %10s\n", "class", "count", "p50", "p99",
              "p99.9", "max");
  auto row = [&](const char *name, const bench::Histogram &h, std::size_t c) {
    std::printf("%-8s %9zu %8.1f %8.1f %8.1f %10.1f\n", name, c,
                bench::toNs(h.percentile(0.5)), bench::toNs(h.percentile(0.99)),
                bench::toNs(h.percentile(0.999)), bench::toNs(h.max()));
    if (dist)
      bench::printDistribution(dist, name, h);
  };
  row("add", add, nAdd);
  row("cancel", cancel, nCancel);
  row("match", match, nMatch);
}
