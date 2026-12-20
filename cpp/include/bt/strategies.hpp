#pragma once

// Two small strategies for the backtester. Both quote passively, one order
// per side, and stop adding to a position at maxPosition shares.
//
// Prices are ITCH units (1e-4 $); NASDAQ's tick for stocks above $1 is one
// cent, 100 units.

#include "bt/backtest.hpp"

#include <cmath>

namespace bt {

inline constexpr Price kTick = 100;

// Fixed-spread market maker with inventory skew, in the spirit of
// Avellaneda and Stoikov (2008). Their reservation price is
//   r = mid - q * gamma * sigma^2 * (T - t)
// (q inventory, gamma risk aversion, sigma volatility, T - t time left): a
// long market maker lowers both quotes so it is more likely to sell than to
// buy. Here gamma * sigma^2 * (T - t) is folded into one constant,
// skewTicks per lot held, and the half-spread around r is fixed instead of
// the paper's optimal one, so there is nothing to estimate.
struct MarketMaker final : Strategy {
  double halfSpreadTicks = 0.5; // 0.5 with a one-tick market = join the touch
  double skewTicks = 0.5;       // reservation shift per lot of inventory
  Qty lot = 100;
  Qty maxPosition = 500;

  Quotes onMarket(const View &v) override {
    if (!v.bid || !v.ask)
      return {};
    const double mid = (v.bid + v.ask) / 2.0;
    const double r =
        mid - skewTicks * kTick * static_cast<double>(v.position) / lot;
    Price bid = static_cast<Price>(
                    std::floor((r - halfSpreadTicks * kTick) / kTick)) *
                kTick;
    Price ask = static_cast<Price>(
                    std::ceil((r + halfSpreadTicks * kTick) / kTick)) *
                kTick;
    bid = std::min(bid, v.ask - kTick); // never cross: passive orders only
    ask = std::max(ask, v.bid + kTick);
    Quotes q{bid, lot, ask, lot};
    if (v.position >= maxPosition)
      q.bidQty = 0;
    if (v.position <= -maxPosition)
      q.askQty = 0;
    return q;
  }
};

// Order-book imbalance at the touch:
//   imb = (bidQty - askQty) / (bidQty + askQty), in [-1, 1].
// A heavy bid queue tends to precede an up-tick (Gould and Bonart 2015,
// "Queue imbalance as a one-tick-ahead price predictor"). So: join the bid
// when imb > threshold, join the ask when imb < -threshold, and otherwise
// only work the side that reduces inventory, unless the signal says that
// side is about to be run over.
struct Imbalance final : Strategy {
  double threshold = 0.6;
  Qty lot = 100;
  Qty maxPosition = 500;

  Quotes onMarket(const View &v) override {
    if (!v.bid || !v.ask || v.bidQty + v.askQty == 0)
      return {};
    const double imb = static_cast<double>(v.bidQty - v.askQty) /
                       static_cast<double>(v.bidQty + v.askQty);
    Quotes q{v.bid, 0, v.ask, 0};
    if ((imb > threshold && v.position < maxPosition) ||
        (v.position < 0 && imb >= -threshold))
      q.bidQty = lot;
    if ((imb < -threshold && v.position > -maxPosition) ||
        (v.position > 0 && imb <= threshold))
      q.askQty = lot;
    return q;
  }
};

} // namespace bt
