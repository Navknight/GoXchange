#pragma once

#include "lob/engine.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

namespace lob::sim {
struct Op {
  enum class Kind : std::uint8_t { Submit, Cancel, Modify };

  Kind kind = Kind::Submit;
  OrderRequest order{};
  std::uint32_t target = 0;
  Price newPrice = 0;
  Qty newQuantity = 0;
};

struct WorkloadConfig {
  std::size_t ops = 1'000'000;
  std::uint64_t seed = 1;
  std::uint32_t traders = 1000;
  Price startMid = 1'000'000;

  double submitShare = 0.50;
  double cancelShare = 0.42;

  double marketShare = 0.02;
  double aggressiveShare = 0.08;
  double fokShare = 0.01;
  double meanTicksFromTouch = 6;
  double recentCancelBias = 0.7;
  Qty maxQuantity = 100;
};

inline std::vector<Op> generateWorkload(const WorkloadConfig &cfg) {
  std::mt19937_64 rng(cfg.seed);
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  std::uniform_int_distribution<TraderId> trader(1, cfg.traders);
  std::uniform_int_distribution<Qty> quantity(1, cfg.maxQuantity);
  std::geometric_distribution<int> depth(1.0 / (1.0 + cfg.meanTicksFromTouch));
  std::uniform_int_distribution<int> through(0, 3);

  std::vector<Op> ops;
  ops.reserve(cfg.ops);
  std::vector<std::uint32_t> open;
  Price mid = cfg.startMid;

  auto pickTarget = [&](bool remove) {
    std::size_t i;
    if (unit(rng) < cfg.recentCancelBias) {
      const std::size_t window = std::min<std::size_t>(open.size(), 64);
      i = open.size() - 1 -
          std::uniform_int_distribution<std::size_t>(0, window - 1)(rng);
    } else {
      i = std::uniform_int_distribution<std::size_t>(0, open.size() - 1)(rng);
    }
    const std::uint32_t target = open[i];
    if (remove) {
      open[i] = open.back();
      open.pop_back();
    }
    return target;
  };

  for (std::size_t n = 0; n < cfg.ops; ++n) {
    if (unit(rng) < 0.02)
      mid += unit(rng) < 0.5 ? -1 : 1;

    const double kind = unit(rng);
    Op op;

    if (open.empty() || kind < cfg.submitShare) {
      OrderRequest &o = op.order;
      o.trader = trader(rng);
      o.side = unit(rng) < 0.5 ? Side::Buy : Side::Sell;
      o.quantity = quantity(rng);
      const int dir = o.side == Side::Buy ? 1 : -1;

      const double style = unit(rng);
      if (style < cfg.marketShare) {
        o.type = OrderType::Market;
        o.tif = TimeInForce::IOC;
      } else if (style < cfg.marketShare + cfg.fokShare) {
        o.tif = TimeInForce::FOK;
        o.price = mid + dir * (1 + through(rng));
      } else if (style < cfg.marketShare + cfg.fokShare + cfg.aggressiveShare) {
        o.tif = unit(rng) < 0.5 ? TimeInForce::IOC : TimeInForce::GTC;
        o.price = mid + dir * (1 + through(rng));
      } else {
        o.price = mid - dir * (1 + depth(rng));
      }
      if (o.type == OrderType::Limit && o.tif == TimeInForce::GTC)
        open.push_back(static_cast<std::uint32_t>(n));
    } else if (kind < cfg.submitShare + cfg.cancelShare) {
      op.kind = Op::Kind::Cancel;
      op.target = pickTarget(true);
      op.order.trader = ops[op.target].order.trader;
    } else {
      op.kind = Op::Kind::Modify;
      op.target = pickTarget(false);
      const OrderRequest &original = ops[op.target].order;
      op.order.trader = original.trader;
      const double what = unit(rng);
      if (what < 0.5) {
        op.newQuantity = 1 + quantity(rng) / 2;
      } else if (what < 0.8) {
        const int dir = original.side == Side::Buy ? 1 : -1;
        op.newPrice = original.price +
                      dir * (unit(rng) < 0.5 ? 1 : -1) * (1 + through(rng) / 2);
      } else {
        op.newQuantity = original.quantity + quantity(rng);
      }
    }
    ops.push_back(op);
  }
  return ops;
}

inline std::vector<Command> toCommands(const std::vector<Op> &ops,
                                       std::uint32_t maxOrders) {
  auto book = std::make_unique<OrderBook<>>(maxOrders);
  std::vector<OrderId> ids(ops.size());
  std::vector<Command> commands(ops.size());
  for (std::size_t i = 0; i < ops.size(); ++i) {
    const Op &op = ops[i];
    Command &c = commands[i];
    c.order.trader = op.order.trader;
    switch (op.kind) {
    case Op::Kind::Submit:
      c.order = op.order;
      ids[i] = book->submit(op.order).id;
      break;
    case Op::Kind::Cancel:
      c.type = Command::Type::Cancel;
      c.id = ids[op.target];
      book->cancel(c.id, c.order.trader);
      break;
    case Op::Kind::Modify:
      c.type = Command::Type::Modify;
      c.id = ids[op.target];
      c.newPrice = op.newPrice;
      c.newQuantity = op.newQuantity;
      book->modify(c.id, c.order.trader, c.newPrice, c.newQuantity);
      break;
    }
  }
  return commands;
}

template <typename Book>
ExecutionReport apply(Book &book, const Op &op, std::vector<OrderId> &ids,
                      std::size_t i) {
  if (op.kind == Op::Kind::Submit) {
    const ExecutionReport r = book.submit(op.order);
    ids[i] = r.id;
    return r;
  }
  if (op.kind == Op::Kind::Cancel)
    return book.cancel(ids[op.target], op.order.trader);
  return book.modify(ids[op.target], op.order.trader, op.newPrice,
                     op.newQuantity);
}

}
