#pragma once

// Tick-level backtest of one symbol on an ITCH 5.0 stream.
//
// Backtest is an itch::Reader handler. Every message goes to the existing
// itch::BookBuilder, which keeps the real exchange book. For the chosen
// symbol (stock locate) it also:
//   1. delivers our in-flight orders and cancels whose arrival time is
//      before this message, and settles mark-outs that are due;
//   2. looks up the referenced order before the book changes (side, price,
//      remaining shares, sequence number) and tells the fill model;
//   3. asks the strategy for its quotes, giving it only a View of the book
//      at this message's timestamp, and sends the orders and cancels needed
//      to get there. They reach the exchange `latencyNs` later.
//
// Time only moves forward with the data: the strategy is called after a
// message is applied and before the next one is read, so it cannot see any
// later event. tests/backtest_test.cpp checks this by cutting the stream
// short and comparing decisions.
//
// Latency: one constant delay from the strategy's decision to the exchange,
// for new orders and cancels alike (an order cancelled in flight can still
// be filled until the cancel lands). Market data reaches the strategy with
// no delay; a feed delay would add to this one.

#include "bt/fill_model.hpp"
#include "itch/book_builder.hpp"
#include "itch/itch.hpp"

#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bt {

// What the strategy sees: the top of the real book and its own position.
struct View {
  Ts ts = 0;
  Price bid = 0, ask = 0; // 0 = that side is empty
  Qty bidQty = 0, askQty = 0;
  Qty position = 0;
};

// What the strategy wants resting: one order per side, qty 0 = none.
struct Quotes {
  Price bid = 0;
  Qty bidQty = 0;
  Price ask = 0;
  Qty askQty = 0;
};

class Strategy {
public:
  virtual ~Strategy() = default;
  virtual Quotes onMarket(const View &v) = 0;
};

struct Config {
  std::uint16_t locate = 0;
  Ts latencyNs = 0;
  Ts start = 0;                                // strategy quotes from here
  Ts end = std::numeric_limits<Ts>::max();     // and cancels everything here
  std::vector<Ts> markouts = {1'000'000, 1'000'000'000}; // horizons, ns
};

struct Results {
  std::vector<Fill> fills;
  std::vector<Qty> positionAfterFill; // inventory path, one per fill
  Qty position = 0;
  std::int64_t cash = 0;   // in ITCH price units (1e-4 $) times shares
  Price lastBid = 0, lastAsk = 0; // the mark: see Backtest::after()
  std::uint64_t ordersSent = 0, ordersAccepted = 0, ordersRejected = 0;
  std::uint64_t ordersFilled = 0; // accepted orders with at least one fill
  std::uint64_t cancelsSent = 0;
  Qty sharesAccepted = 0, sharesFilled = 0;
  Qty maxLong = 0, maxShort = 0;
  // Mark-out per horizon: sum over fills of sign * (mid(t+h) - price) * qty,
  // sign +1 for a buy. Index 0 is h = 0 (mid just before the fill).
  std::vector<std::int64_t> markoutSum;
  std::vector<Qty> markoutShares;
  std::uint64_t strategyCalls = 0;
  std::uint64_t fifoViolations = 0;

  // P&L in ITCH price units, marking the position at the last mid, or at the
  // price we could close it at (the bid when long, the ask when short).
  std::int64_t pnlAtMid() const {
    return cash + position * (lastBid + lastAsk) / 2;
  }
  std::int64_t pnlAtTouch() const {
    return cash + position * (position > 0 ? lastBid : lastAsk);
  }
  bool operator==(const Results &) const = default;
};

class Backtest {
public:
  Backtest(const itch::Plan &plan, Strategy &s, Config cfg)
      : book_(plan), strategy_(s), cfg_(std::move(cfg)),
        due_(cfg_.markouts.size()) {
    res_.markoutSum.assign(cfg_.markouts.size() + 1, 0);
    res_.markoutShares.assign(cfg_.markouts.size() + 1, 0);
  }

  // ---- itch::Reader handler ----------------------------------------------
  void onSystemEvent(const itch::SystemEvent &m) { book_.onSystemEvent(m); }
  void onStockDirectory(const itch::StockDirectory &m) {
    book_.onStockDirectory(m);
  }
  void onTrade(const itch::Trade &m) { book_.onTrade(m); } // hidden: no fill
  void onOther(char t, const std::uint8_t *p, std::size_t n) {
    book_.onOther(t, p, n);
  }

  void onAddOrder(const itch::AddOrder &m) {
    if (!mine(m.h))
      return book_.onAddOrder(m);
    book_.onAddOrder(m);
    if (book_.order(m.h.locate, m.ref))
      seq_[m.ref] = fm_.stamp();
    after(m.h.timestamp);
  }
  void onOrderExecuted(const itch::OrderExecuted &m) {
    if (!mine(m.h))
      return book_.onOrderExecuted(m);
    reduce(m.ref, m.shares, true, m.h.timestamp);
    book_.onOrderExecuted(m);
    forgetIfGone(m.ref);
    after(m.h.timestamp);
  }
  void onOrderExecutedWithPrice(const itch::OrderExecutedWithPrice &m) {
    if (!mine(m.h))
      return book_.onOrderExecutedWithPrice(m);
    reduce(m.ref, m.shares, true, m.h.timestamp);
    book_.onOrderExecutedWithPrice(m);
    forgetIfGone(m.ref);
    after(m.h.timestamp);
  }
  void onOrderCancel(const itch::OrderCancel &m) {
    if (!mine(m.h))
      return book_.onOrderCancel(m);
    reduce(m.ref, m.shares, false, m.h.timestamp);
    book_.onOrderCancel(m);
    forgetIfGone(m.ref);
    after(m.h.timestamp);
  }
  void onOrderDelete(const itch::OrderDelete &m) {
    if (!mine(m.h))
      return book_.onOrderDelete(m);
    reduce(m.ref, kAll, false, m.h.timestamp);
    book_.onOrderDelete(m);
    seq_.erase(m.ref);
    after(m.h.timestamp);
  }
  void onOrderReplace(const itch::OrderReplace &m) {
    if (!mine(m.h))
      return book_.onOrderReplace(m);
    reduce(m.oldRef, kAll, false, m.h.timestamp);
    book_.onOrderReplace(m);
    seq_.erase(m.oldRef);
    if (book_.order(m.h.locate, m.newRef))
      seq_[m.newRef] = fm_.stamp(); // back of the queue
    after(m.h.timestamp);
  }

  // ---- results -----------------------------------------------------------
  const Results &results() {
    res_.fifoViolations = fm_.fifoViolations();
    return res_;
  }
  const itch::BookBuilder &book() const noexcept { return book_; }
  const FillModel &fillModel() const noexcept { return fm_; }

private:
  static constexpr Qty kAll = std::numeric_limits<Qty>::max();

  struct Action {
    Ts at;
    bool cancel;
    std::uint64_t id;
  };
  struct Due {
    Ts at;
    std::size_t fill;
  };

  bool mine(const itch::Header &h) {
    if (h.locate != cfg_.locate)
      return false;
    before(h.timestamp);
    return true;
  }

  // Everything that happens strictly before a message at time `t`.
  void before(Ts t) {
    while (!pending_.empty() && pending_.front().at < t) {
      const Action a = pending_.front();
      pending_.pop_front();
      if (a.cancel)
        fm_.cancelArrived(a.id);
      else
        deliver(a.id);
    }
    for (std::size_t h = 0; h < due_.size(); ++h)
      while (!due_[h].empty() && due_[h].front().at < t) {
        settle(h + 1, due_[h].front().fill, mid_);
        due_[h].pop_front();
      }
  }

  void deliver(std::uint64_t id) {
    const OwnOrder *o = fm_.find(id);
    if (!o)
      return;
    const Qty level = levelQty(o->side, o->price);
    const Qty qty = o->qty;
    if (fm_.arrive(id, bid_, ask_, level) == Arrival::Accepted) {
      ++res_.ordersAccepted;
      res_.sharesAccepted += qty;
    } else {
      ++res_.ordersRejected;
    }
  }

  // Displayed quantity at one price, from the real book.
  Qty levelQty(Side side, Price price) {
    book_.bookFor(cfg_.locate)->snapshot(kDepth, bids_, asks_);
    for (const lob::LevelView &l : side == Side::Buy ? bids_ : asks_)
      if (l.price == price)
        return l.quantity;
    // shortcut: a price deeper than kDepth levels reads as an empty level;
    // the strategies here quote at or inside the touch, so it never happens.
    return 0;
  }

  void reduce(std::uint64_t ref, Qty shares, bool execution, Ts ts) {
    const lob::Order *o = book_.order(cfg_.locate, ref);
    const auto it = seq_.find(ref);
    if (!o || it == seq_.end())
      return; // the book builder counts the anomaly
    shares = std::min<Qty>(shares, o->remaining);
    fills_.clear();
    fm_.onReduce(o->side, o->price, it->second, shares, execution, ts,
                 fills_);
    for (const Fill &f : fills_)
      record(f);
  }

  void forgetIfGone(std::uint64_t ref) {
    if (!book_.order(cfg_.locate, ref))
      seq_.erase(ref);
  }

  void record(const Fill &f) {
    const Qty signedQty = f.side == Side::Buy ? f.qty : -f.qty;
    res_.position += signedQty;
    res_.cash -= signedQty * f.price;
    res_.sharesFilled += f.qty;
    if (filledOrders_.insert(f.order).second)
      ++res_.ordersFilled;
    res_.maxLong = std::max(res_.maxLong, res_.position);
    res_.maxShort = std::min(res_.maxShort, res_.position);
    res_.fills.push_back(f);
    res_.positionAfterFill.push_back(res_.position);
    const std::size_t i = res_.fills.size() - 1;
    if (mid_)
      settle(0, i, mid_); // h = 0: the mid we were filled against
    for (std::size_t h = 0; h < due_.size(); ++h)
      due_[h].push_back({f.ts + cfg_.markouts[h], i});
  }

  // mid is in half price units (bid + ask) so it stays an integer.
  void settle(std::size_t h, std::size_t fill, std::int64_t mid2) {
    if (mid2 == 0)
      return;
    const Fill &f = res_.fills[fill];
    const std::int64_t edge2 =
        f.side == Side::Buy ? mid2 - 2 * f.price : 2 * f.price - mid2;
    res_.markoutSum[h] += edge2 * f.qty; // still doubled; halved on output
    res_.markoutShares[h] += f.qty;
  }

  // The book has absorbed the message at `t`: refresh the top, then let the
  // strategy decide.
  void after(Ts t) {
    const itch::Bbo b = book_.bbo(cfg_.locate);
    bid_ = b.bid;
    ask_ = b.ask;
    if (bid_ && ask_) {
      mid_ = bid_ + ask_;
      // The mark for the final position: the last two-sided book while we
      // are trading. After the window, once our last order is gone, it stays
      // put (late in the day the book thins out and finally empties).
      if (t < cfg_.end || !fm_.orders().empty()) {
        res_.lastBid = bid_;
        res_.lastAsk = ask_;
      }
    }
    if (t < cfg_.start)
      return;
    Quotes q{};
    if (t < cfg_.end) {
      book_.bookFor(cfg_.locate)->snapshot(1, bids_, asks_);
      const View v{t,
                   bid_,
                   ask_,
                   bids_.empty() ? 0 : bids_[0].quantity,
                   asks_.empty() ? 0 : asks_[0].quantity,
                   res_.position};
      q = strategy_.onMarket(v);
      ++res_.strategyCalls;
    }
    reconcile(Side::Buy, q.bid, q.bidQty, t);
    reconcile(Side::Sell, q.ask, q.askQty, t);
  }

  // Keeps one working order per side at the wanted price: cancel the old
  // one if the price changed (or no order is wanted), send a new one.
  void reconcile(Side side, Price price, Qty qty, Ts t) {
    bool have = false;
    for (const OwnOrder &o : fm_.orders()) {
      if (o.side != side || o.cancelSent)
        continue;
      if (qty > 0 && o.price == price) {
        have = true;
        continue;
      }
      fm_.markCancelSent(o.id); // flags only: the vector is not resized
      pending_.push_back({t + cfg_.latencyNs, true, o.id});
      ++res_.cancelsSent;
    }
    if (have || qty <= 0 || price <= 0)
      return;
    const std::uint64_t id = ++nextId_;
    fm_.submit(id, side, price, qty);
    pending_.push_back({t + cfg_.latencyNs, false, id});
    ++res_.ordersSent;
  }

  static constexpr std::size_t kDepth = 64;

  itch::BookBuilder book_;
  Strategy &strategy_;
  Config cfg_;
  FillModel fm_;
  std::unordered_map<std::uint64_t, std::uint64_t> seq_; // ref -> sequence
  std::deque<Action> pending_; // constant latency keeps it sorted by time
  std::vector<std::deque<Due>> due_;
  std::vector<Fill> fills_;
  std::unordered_set<std::uint64_t> filledOrders_;
  std::vector<lob::LevelView> bids_, asks_;
  Results res_;
  Price bid_ = 0, ask_ = 0;
  std::int64_t mid_ = 0; // bid + ask of the last two-sided book
  std::uint64_t nextId_ = 0;
};

} // namespace bt
