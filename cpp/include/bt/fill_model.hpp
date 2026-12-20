#pragma once

// Simulated exchange side of the backtester: our own passive orders, their
// place in the price-level queue, and when they get filled.
//
// The data is ITCH, which is market-by-order: every resting order on the
// exchange has its own reference number, and every execution, cancel and
// delete names the order it touched. So our queue position does not have to
// be guessed with a probability model (as it must be from price-level data);
// it can be tracked exactly, under one assumption: displayed orders at a
// price are filled first-in first-out, which is NASDAQ's price-time rule.
//
// How the tracking works. Every market order added to the replayed book gets
// a sequence number from stamp(). When our order reaches the exchange it also
// gets one, and its `ahead` is the displayed quantity already resting at its
// price. After that:
//   - a cancel, delete or replace of an order at our price with a smaller
//     sequence number (it was there before us) takes its shares off `ahead`;
//   - an execution of such an order also takes its shares off `ahead`;
//   - a cancel of an order behind us changes nothing for us;
//   - an execution of an order BEHIND us, once nothing is ahead, means the
//     incoming order went past our position: we are filled;
//   - an execution on our side at a price worse than ours (a lower bid, a
//     higher ask) means our whole level was taken out: we are filled.
// The fill quantity is min(our remaining, executed shares): conservative,
// since in reality the aggressor might have been larger than what the feed
// shows reaching the order behind us.
//
// What is NOT modelled (see docs/BACKTESTER_LEARNING.md):
//   - our order does not change the replayed book (no market impact): the
//     orders behind us still trade in the data even when we would have
//     absorbed that volume;
//   - hidden and midpoint orders ('P' trades) never fill us;
//   - a new market order that would cross our resting order (it would trade
//     with us in reality) is not treated as a fill.

#include "lob/types.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bt {

using Ts = std::uint64_t; // nanoseconds since midnight, as in ITCH
using lob::Price;
using lob::Qty;
using lob::Side;

struct Fill {
  Ts ts = 0;
  std::uint64_t order = 0;
  Side side = Side::Buy;
  Price price = 0;
  Qty qty = 0;
  bool operator==(const Fill &) const = default;
};

struct OwnOrder {
  std::uint64_t id = 0;
  Side side = Side::Buy;
  Price price = 0;
  Qty qty = 0;
  Qty remaining = 0;
  Qty ahead = 0;         // displayed shares in front of us at our price
  std::uint64_t seq = 0; // our place in time priority
  bool live = false;     // false while the new-order message is in flight
  bool cancelSent = false;
};

enum class Arrival : std::uint8_t { Accepted, WouldCross, Unknown };

// Better price for the side: higher bid, lower ask.
inline bool better(Side s, Price a, Price b) noexcept {
  return s == Side::Buy ? a > b : a < b;
}

class FillModel {
public:
  // A new sequence number; called for every order that joins the book.
  std::uint64_t stamp() noexcept { return ++seq_; }

  // The strategy sent a new order; it is in flight until arrive().
  void submit(std::uint64_t id, Side side, Price price, Qty qty) {
    orders_.push_back({id, side, price, qty, qty, 0, 0, false, false});
  }

  // The new-order message reached the exchange. Post-only: an order that
  // would trade against the current best opposite price is rejected (we
  // only model passive orders). `levelQty` is the displayed quantity already
  // resting at the order's price on its side.
  Arrival arrive(std::uint64_t id, Price bestBid, Price bestAsk,
                 Qty levelQty) {
    OwnOrder *o = find(id);
    if (!o)
      return Arrival::Unknown; // cancelled before it arrived
    const bool crosses = o->side == Side::Buy
                             ? bestAsk != 0 && o->price >= bestAsk
                             : bestBid != 0 && o->price <= bestBid;
    if (crosses) {
      erase(id);
      return Arrival::WouldCross;
    }
    o->live = true;
    o->ahead = levelQty;
    o->seq = stamp();
    return Arrival::Accepted;
  }

  void markCancelSent(std::uint64_t id) {
    if (OwnOrder *o = find(id))
      o->cancelSent = true;
  }

  // The cancel reached the exchange: whatever is left is removed.
  void cancelArrived(std::uint64_t id) { erase(id); }

  // A displayed market order at (side, price) with sequence number `seq`
  // lost `shares`: executed if `execution`, otherwise cancelled, deleted or
  // replaced away. Appends our fills to `out`.
  void onReduce(Side side, Price price, std::uint64_t seq, Qty shares,
                bool execution, Ts ts, std::vector<Fill> &out) {
    for (OwnOrder &o : orders_) {
      if (!o.live || o.side != side || shares <= 0)
        continue;
      if (price == o.price) {
        if (seq < o.seq) {
          o.ahead = std::max<Qty>(0, o.ahead - shares);
        } else if (execution) {
          if (o.ahead == 0)
            fill(o, shares, ts, out);
          else
            ++fifoViolations_; // traded behind us while orders were ahead
        }
      } else if (execution && better(side, o.price, price)) {
        fill(o, shares, ts, out); // our level was traded through
      }
    }
    std::erase_if(orders_, [](const OwnOrder &o) { return o.remaining == 0; });
  }

  const std::vector<OwnOrder> &orders() const noexcept { return orders_; }
  OwnOrder *find(std::uint64_t id) noexcept {
    for (OwnOrder &o : orders_)
      if (o.id == id)
        return &o;
    return nullptr;
  }
  // Executions behind one of our orders while the data still had orders in
  // front of it; a check on the FIFO assumption, never a fill.
  std::uint64_t fifoViolations() const noexcept { return fifoViolations_; }

private:
  static void fill(OwnOrder &o, Qty shares, Ts ts, std::vector<Fill> &out) {
    const Qty q = std::min(o.remaining, shares);
    o.remaining -= q;
    out.push_back({ts, o.id, o.side, o.price, q});
  }

  void erase(std::uint64_t id) {
    std::erase_if(orders_, [&](const OwnOrder &o) { return o.id == id; });
  }

  std::vector<OwnOrder> orders_; // a handful at most
  std::uint64_t seq_ = 0;
  std::uint64_t fifoViolations_ = 0;
};

} // namespace bt
