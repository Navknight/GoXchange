#pragma once

// The exchange side: one lob::OrderBook per symbol behind a command/event
// interface. Session threads send Commands (already risk-checked) and get
// Events back for their own orders. The Matcher itself is single-threaded;
// the gateway runs it on its own pinned thread fed by an MPSC queue, and the
// tests and the in-process benchmark call process() directly.
//
// Orders are named by (account, handle): the handle is a small slot index the
// session picks, so a cancel can follow an enter before the session has heard
// back. The Matcher maps it to the book's generation-checked OrderId; a cancel
// or replace for an order that already died (filled while the request was in
// flight) finds a stale id, the book reports UnknownOrder and the request is
// dropped silently, as OUCH specifies for superfluous cancels.
//
// Event order follows OUCH: an order's Accepted (or Replaced) comes before
// the executions it caused on entry, so the taker's fills are held in a
// preallocated buffer while the book matches and sent after the response.

#include "gw/ouch.hpp"
#include "lob/order_book.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace gw {

struct Command {
  enum class Type : std::uint8_t { Enter, Replace, Cancel };
  Type type = Type::Enter;
  lob::Side side = lob::Side::Buy;
  bool ioc = false;
  char reason = ouch::cancel::User; // Cancel: reason to report
  std::uint16_t account = 0;
  std::uint16_t symbol = 0;
  std::uint32_t handle = 0;
  // Enter: shares. Replace: total shares liable, executions included.
  // Cancel: new intended order size, executions included; 0 cancels all.
  std::uint32_t quantity = 0;
  std::uint64_t price = 0;
  std::uint64_t t0 = 0; // carried through for latency measurement
};
static_assert(sizeof(Command) <= 32);

struct Event {
  enum class Type : std::uint8_t { Accepted, Replaced, Executed, Canceled, Rejected };
  Type type = Type::Accepted;
  char code = 0; // Executed: liquidity flag; Canceled: reason
  std::uint16_t reject = 0;
  std::uint32_t handle = 0;
  std::uint32_t quantity = 0; // executed or canceled shares
  std::uint32_t leaves = 0;   // shares still open after this event
  std::uint64_t price = 0;    // execution price
  std::uint64_t ref = 0;      // Accepted/Replaced: order ref; Executed: match
  std::uint64_t t0 = 0;
};
static_assert(sizeof(Event) <= 48);

// Sink: callable as sink(std::uint16_t account, const Event &).
template <typename Sink> class Matcher {
  struct Owner {
    std::uint16_t account;
    std::uint32_t handle;
  };

  struct Listener {
    Matcher *m;
    std::uint16_t symbol;
    void onTrade(const lob::Trade &t) noexcept { m->onTrade(symbol, t); }
  };
  using Book = lob::OrderBook<Listener>;

public:
  Matcher(std::size_t symbols, std::uint32_t maxOrdersPerBook,
          std::size_t accounts, std::uint32_t maxOrdersPerAccount, Sink sink)
      : sink_(std::move(sink)), owners_(symbols),
        ids_(accounts, std::vector<lob::OrderId>(maxOrdersPerAccount)) {
    for (std::size_t s = 0; s < symbols; ++s) {
      books_.push_back(std::make_unique<Book>(
          maxOrdersPerBook, Listener{this, static_cast<std::uint16_t>(s)}));
      owners_[s].resize(maxOrdersPerBook);
    }
    takerFills_.reserve(maxOrdersPerBook);
  }

  void process(const Command &c) {
    switch (c.type) {
    case Command::Type::Enter:
      enter(c);
      break;
    case Command::Type::Replace:
      replace(c);
      break;
    case Command::Type::Cancel:
      cancel(c);
      break;
    }
  }

  const Book &book(std::uint16_t s) const noexcept { return *books_[s]; }

private:
  static lob::TraderId trader(std::uint16_t account) noexcept {
    return static_cast<lob::TraderId>(account) + 1;
  }

  void emit(std::uint16_t account, const Event &e) { sink_(account, e); }

  void enter(const Command &c) {
    Book &book = *books_[c.symbol];
    taker_ = {c.account, c.handle};
    t0_ = c.t0;
    takerFills_.clear();
    const lob::ExecutionReport r = book.submit(
        {trader(c.account), c.side, lob::OrderType::Limit,
         c.ioc ? lob::TimeInForce::IOC : lob::TimeInForce::GTC,
         static_cast<lob::Price>(c.price), c.quantity});
    Event e;
    e.handle = c.handle;
    e.t0 = c.t0;
    if (r.status == lob::OrderStatus::Rejected) {
      e.type = Event::Type::Rejected;
      e.reject = 0x000A; // processing error: the book refused (full)
      return emit(c.account, e);
    }
    e.type = Event::Type::Accepted;
    e.ref = ++orderRef_;
    e.leaves = c.quantity;
    emit(c.account, e);
    finishTaker(c.account, c.handle, r, c.quantity - r.filled);
    if (r.status == lob::OrderStatus::Resting) {
      owners_[c.symbol][slot(r.id)] = {c.account, c.handle};
      ids_[c.account][c.handle] = r.id;
    }
  }

  void replace(const Command &c) {
    Book &book = *books_[c.symbol];
    const lob::OrderId id = ids_[c.account][c.handle];
    const lob::Order *o = book.find(id);
    if (!o || o->trader != trader(c.account))
      return; // order no longer live: OUCH ignores the replace
    const lob::Qty traded = o->quantity - o->remaining;
    const std::uint32_t remaining = static_cast<std::uint32_t>(o->remaining);
    if (c.quantity <= traded) { // nothing left to expose: cancel instead
      book.cancel(id, trader(c.account));
      return emitCanceled(c.account, c.handle, remaining, 0,
                          ouch::cancel::User, c.t0);
    }
    taker_ = {c.account, c.handle};
    t0_ = c.t0;
    takerFills_.clear();
    const std::uint32_t exposed = c.quantity - static_cast<std::uint32_t>(traded);
    const lob::ExecutionReport r =
        book.modify(id, trader(c.account), static_cast<lob::Price>(c.price),
                    c.quantity);
    if (r.status == lob::OrderStatus::Rejected)
      return; // not reachable with checked terms; keep the old order
    Event e;
    e.type = Event::Type::Replaced;
    e.handle = c.handle;
    e.ref = ++orderRef_;
    e.leaves = exposed;
    e.t0 = c.t0;
    emit(c.account, e);
    finishTaker(c.account, c.handle, r,
                exposed - static_cast<std::uint32_t>(r.filled));
  }

  void cancel(const Command &c) {
    Book &book = *books_[c.symbol];
    const lob::OrderId id = ids_[c.account][c.handle];
    const lob::Order *o = book.find(id);
    if (!o || o->trader != trader(c.account))
      return; // superfluous cancel: ignored
    const lob::Qty traded = o->quantity - o->remaining;
    const std::uint32_t before = static_cast<std::uint32_t>(o->remaining);
    if (c.quantity <= traded) {
      book.cancel(id, trader(c.account));
      return emitCanceled(c.account, c.handle, before, 0, c.reason, c.t0);
    }
    if (c.quantity >= o->quantity)
      return; // would not reduce anything
    // Same price, smaller size: the book shrinks it in place, keeping its
    // place in the queue.
    const lob::ExecutionReport r =
        book.modify(id, trader(c.account), 0, c.quantity);
    emitCanceled(c.account, c.handle,
                 before - static_cast<std::uint32_t>(r.leaves),
                 static_cast<std::uint32_t>(r.leaves), c.reason, c.t0);
  }

  // After submit/modify: the taker's fills, then the part that did not rest.
  void finishTaker(std::uint16_t account, std::uint32_t handle,
                   const lob::ExecutionReport &r, std::uint32_t unfilled) {
    for (const Event &f : takerFills_)
      emit(account, f);
    if (r.status == lob::OrderStatus::Cancelled && unfilled > 0)
      emitCanceled(account, handle, unfilled, 0,
                   r.reason == lob::Reason::SelfTrade ? ouch::cancel::SelfMatch
                                                      : ouch::cancel::Ioc,
                   t0_);
  }

  void emitCanceled(std::uint16_t account, std::uint32_t handle,
                    std::uint32_t qty, std::uint32_t leaves, char reason,
                    std::uint64_t t0) {
    Event e;
    e.type = Event::Type::Canceled;
    e.code = reason;
    e.handle = handle;
    e.quantity = qty;
    e.leaves = leaves;
    e.t0 = t0;
    emit(account, e);
  }

  void onTrade(std::uint16_t symbol, const lob::Trade &t) {
    const Book &book = *books_[symbol];
    const std::uint64_t match = ++match_;
    // The book calls this before it releases a filled maker, so both orders
    // can still be looked up for what they have left.
    const Owner maker = owners_[symbol][slot(t.maker)];
    Event m;
    m.type = Event::Type::Executed;
    m.code = 'A'; // added liquidity
    m.handle = maker.handle;
    m.quantity = static_cast<std::uint32_t>(t.quantity);
    m.leaves = static_cast<std::uint32_t>(book.find(t.maker)->remaining);
    m.price = static_cast<std::uint64_t>(t.price);
    m.ref = match;
    emit(maker.account, m);

    Event k = m;
    k.code = 'R'; // removed liquidity
    k.handle = taker_.handle;
    k.leaves = static_cast<std::uint32_t>(book.find(t.taker)->remaining);
    k.t0 = t0_;
    takerFills_.push_back(k); // capacity reserved: no allocation
  }

  static std::uint32_t slot(lob::OrderId id) noexcept {
    return static_cast<std::uint32_t>(id);
  }

  Sink sink_;
  std::vector<std::unique_ptr<Book>> books_;
  std::vector<std::vector<Owner>> owners_;      // [symbol][book slot]
  std::vector<std::vector<lob::OrderId>> ids_; // [account][handle]
  std::vector<Event> takerFills_;
  Owner taker_{};
  std::uint64_t t0_ = 0;
  std::uint64_t orderRef_ = 0;
  std::uint64_t match_ = 0;
};

}
