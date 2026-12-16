#include "lob/engine.hpp"
#include "lob/order_book.hpp"
#include "timing.hpp"
#include "workload.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace lob;

namespace {
constexpr TraderId kDepth = 1, kTaker = 2;

struct Tracked {
  std::size_t op;
  Qty qty;
};

struct Replay {
  std::vector<sim::Op> ops;
  std::size_t warm = 0;
  std::size_t levels = 0, trades = 0;
};

sim::Op submitOp(Side side, Price p, Qty q, TraderId t, TimeInForce tif) {
  sim::Op op;
  op.order = {t, side, OrderType::Limit, tif, p, q};
  return op;
}

// Turns recorded level updates and trades into book commands. A scratch book
// runs alongside so cancels of orders that trades already consumed are dropped.
Replay load(const char *path) {
  std::ifstream in(path);
  if (!in) {
    std::fprintf(stderr, "cannot open %s\n", path);
    std::exit(1);
  }
  Replay out;
  auto book = std::make_unique<OrderBook<>>(1u << 20);
  std::vector<OrderId> ids;
  std::map<std::pair<Side, Price>, Tracked> live;

  auto push = [&](const sim::Op &op) {
    ExecutionReport r;
    if (op.kind == sim::Op::Kind::Cancel) {
      r = book->cancel(ids[op.target], op.order.trader);
    } else {
      r = book->submit(op.order);
    }
    if (r.status == OrderStatus::Rejected && op.kind == sim::Op::Kind::Cancel)
      return r;
    ids.push_back(r.id);
    out.ops.push_back(op);
    return r;
  };

  char kind, s;
  long long price, qty;
  while (in >> kind >> s >> price >> qty) {
    const Side side = s == 'B' ? Side::Buy : Side::Sell;
    if (kind == 'T') {
      push(submitOp(side, price, qty, kTaker, TimeInForce::IOC));
      ++out.trades;
      continue;
    }
    auto it = live.find({side, price});
    if (it != live.end()) {
      if (it->second.qty == qty)
        continue;
      sim::Op c;
      c.kind = sim::Op::Kind::Cancel;
      c.target = static_cast<std::uint32_t>(it->second.op);
      c.order.trader = kDepth;
      push(c);
      live.erase(it);
    }
    if (qty > 0) {
      const std::size_t at = out.ops.size();
      push(submitOp(side, price, qty, kDepth, TimeInForce::GTC));
      live[{side, price}] = {at, qty};
    }
    if (kind == 'S')
      out.warm = out.ops.size();
    else
      ++out.levels;
  }
  return out;
}

ExecutionReport apply(OrderBook<> &book, const sim::Op &op,
                      std::vector<OrderId> &ids, std::size_t i) {
  if (op.kind == sim::Op::Kind::Cancel)
    return book.cancel(ids[op.target], op.order.trader);
  const ExecutionReport r = book.submit(op.order);
  ids[i] = r.id;
  return r;
}
}

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: bench_replay <capture.txt> [core=2] [dist]\n");
    return 1;
  }
  const int cpu = argc > 2 ? std::atoi(argv[2]) : 2;
  std::FILE *dist = argc > 3 ? std::fopen(argv[3], "w") : nullptr;
  pinThisThread(cpu);

  const Replay rp = load(argv[1]);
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
