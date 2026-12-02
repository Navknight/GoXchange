#include "lob/order_book.hpp"
#include "map_order_book.hpp"
#include "timing.hpp"
#include "workload.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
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

}

int main(int argc, char **argv) {
  sim::WorkloadConfig cfg;
  cfg.ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 4'000'000;
  const std::vector<sim::Op> ops = sim::generateWorkload(cfg);

  std::printf("replay of %zu ops (latency in ns)\n", ops.size());
  bench::printLatencyHeader("");
  replay(
      "lob", [] { return std::make_unique<OrderBook<TradeCounter>>(1u << 21); },
      ops, 5);
  replay(
      "std::map",
      [] { return std::make_unique<ref::MapOrderBook<TradeCounter>>(); }, ops,
      3);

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
