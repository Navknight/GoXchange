#pragma once

#include "lob/order_book.hpp"
#include "workload.hpp"

#include <istream>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace lob::sim {
constexpr TraderId kDepth = 1, kTaker = 2;

struct Tracked {
  std::size_t op;
  Qty qty;
};

struct Replay {
  std::vector<Op> ops;
  std::size_t warm = 0;
  std::size_t levels = 0, trades = 0;
};

inline Op submitOp(Side side, Price p, Qty q, TraderId t, TimeInForce tif) {
  Op op;
  op.order = {t, side, OrderType::Limit, tif, p, q};
  return op;
}

// Turns recorded level updates and trades into book commands. A scratch book
// runs alongside so cancels of orders that trades already consumed are dropped.
inline Replay loadReplay(std::istream &in) {
  Replay out;
  auto book = std::make_unique<OrderBook<>>(1u << 20);
  std::vector<OrderId> ids;
  std::map<std::pair<Side, Price>, Tracked> live;

  auto push = [&](const Op &op) {
    ExecutionReport r;
    if (op.kind == Op::Kind::Cancel) {
      r = book->cancel(ids[op.target], op.order.trader);
    } else {
      r = book->submit(op.order);
    }
    if (r.status == OrderStatus::Rejected && op.kind == Op::Kind::Cancel)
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
      Op c;
      c.kind = Op::Kind::Cancel;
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

}
