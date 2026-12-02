#include "lob/order_book.hpp"
#include "map_order_book.hpp"
#include "workload.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

using namespace lob;

namespace {
struct Recorder {
  std::vector<Trade> *trades;
  void onTrade(const Trade &t) { trades->push_back(t); }
};

template <typename Book> struct Subject {
  std::vector<Trade> trades;
  Book book;
  std::vector<OrderId> idOfOp;
  std::unordered_map<OrderId, std::uint32_t> opOf;

  template <typename... Args>
  explicit Subject(std::size_t ops, Args &&...args)
      : book(std::forward<Args>(args)..., Recorder{&trades}),
        idOfOp(ops, kInvalidOrderId) {}

  ExecutionReport apply(const sim::Op &op, std::uint32_t index) {
    trades.clear();
    switch (op.kind) {
    case sim::Op::Kind::Submit: {
      const ExecutionReport r = book.submit(op.order);
      idOfOp[index] = r.id;
      opOf[r.id] = index;
      return r;
    }
    case sim::Op::Kind::Cancel:
      return book.cancel(idOfOp[op.target], op.order.trader);
    case sim::Op::Kind::Modify:
      return book.modify(idOfOp[op.target], op.order.trader, op.newPrice,
                         op.newQuantity);
    }
    return {};
  }

  std::int64_t origin(OrderId id, std::uint32_t current) const {
    auto it = opOf.find(id);
    return it == opOf.end() ? current : it->second;
  }
};

void runDifferential(const sim::WorkloadConfig &cfg) {
  const std::vector<sim::Op> ops = sim::generateWorkload(cfg);

  Subject<OrderBook<Recorder>> fast(ops.size(), 1u << 20);
  Subject<ref::MapOrderBook<Recorder>> slow(ops.size());

  std::vector<LevelView> fastBids, fastAsks, slowBids, slowAsks;

  for (std::uint32_t i = 0; i < ops.size(); ++i) {
    const ExecutionReport a = fast.apply(ops[i], i);
    const ExecutionReport b = slow.apply(ops[i], i);

    ASSERT_EQ(a.status, b.status) << "op " << i;
    ASSERT_EQ(a.reason, b.reason) << "op " << i;
    ASSERT_EQ(a.filled, b.filled) << "op " << i;
    ASSERT_EQ(a.leaves, b.leaves) << "op " << i;
    ASSERT_EQ(a.id == kInvalidOrderId, b.id == kInvalidOrderId) << "op " << i;

    ASSERT_EQ(fast.trades.size(), slow.trades.size()) << "op " << i;
    for (std::size_t t = 0; t < fast.trades.size(); ++t) {
      const Trade &x = fast.trades[t];
      const Trade &y = slow.trades[t];
      ASSERT_EQ(x.price, y.price) << "op " << i;
      ASSERT_EQ(x.quantity, y.quantity) << "op " << i;
      ASSERT_EQ(x.takerSide, y.takerSide) << "op " << i;
      ASSERT_EQ(fast.origin(x.maker, i), slow.origin(y.maker, i)) << "op " << i;
      ASSERT_EQ(fast.origin(x.taker, i), slow.origin(y.taker, i)) << "op " << i;
    }

    if (i % 97 == 0 || i + 1 == ops.size()) {
      fast.book.snapshot(1u << 20, fastBids, fastAsks);
      slow.book.snapshot(1u << 20, slowBids, slowAsks);
      ASSERT_EQ(fastBids, slowBids) << "op " << i;
      ASSERT_EQ(fastAsks, slowAsks) << "op " << i;
      ASSERT_EQ(fast.book.orderCount(), slow.book.orderCount()) << "op " << i;
    }
  }
}

}

TEST(Differential, DefaultFlow) {
  sim::WorkloadConfig cfg;
  cfg.ops = 300'000;
  cfg.seed = 1;
  runDifferential(cfg);
}

TEST(Differential, FewTradersManySelfTrades) {
  sim::WorkloadConfig cfg;
  cfg.ops = 200'000;
  cfg.seed = 2;
  cfg.traders = 3;
  runDifferential(cfg);
}

TEST(Differential, AggressiveFlowWithDeepSweeps) {
  sim::WorkloadConfig cfg;
  cfg.ops = 200'000;
  cfg.seed = 3;
  cfg.marketShare = 0.10;
  cfg.aggressiveShare = 0.30;
  cfg.fokShare = 0.10;
  cfg.maxQuantity = 1000;
  runDifferential(cfg);
}

TEST(Differential, ModifyHeavyFlow) {
  sim::WorkloadConfig cfg;
  cfg.ops = 200'000;
  cfg.seed = 4;
  cfg.submitShare = 0.4;
  cfg.cancelShare = 0.2;
  cfg.traders = 10;
  runDifferential(cfg);
}

TEST(Differential, ManySeeds) {
  for (std::uint64_t seed = 10; seed < 40; ++seed) {
    sim::WorkloadConfig cfg;
    cfg.ops = 20'000;
    cfg.seed = seed;
    cfg.traders = 1 + static_cast<std::uint32_t>(seed % 7);
    cfg.meanTicksFromTouch = 1 + static_cast<double>(seed % 5);
    SCOPED_TRACE(seed);
    runDifferential(cfg);
    if (HasFatalFailure())
      return;
  }
}
