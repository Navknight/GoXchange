#pragma once

// Rebuilds per-symbol limit order books from ITCH 5.0 messages, using the
// repo's lob::OrderBook for each symbol.
//
// How ITCH describes a book: an Add carries a new order reference number,
// side, shares and price. Every later message about that order (Execute,
// Cancel, Delete, Replace) carries only the reference number, so the handler
// needs a map from reference number to the order. Here that map stores the
// id lob::OrderBook handed back when the order was rested; the book itself
// knows the order's side, price and remaining shares.
//
//   A/F add      -> book.rest(): rest at the back of the price level
//   E   execute  -> book.reduce(shares): order stays, keeps queue position
//   C   execute at another price -> same as E (the resting order still
//                   shrinks by `shares`; the print price only matters for
//                   trade reporting)
//   X   partial cancel -> book.reduce(shares)
//   D   delete   -> book.cancel(): remove whatever is left
//   U   replace  -> delete the old order, add a new reference number with the
//                   new shares and price on the SAME side (U carries no side
//                   field). The new order goes to the back of the queue: a
//                   replace loses time priority.
//   P   trade    -> counted only; it reports a hidden order, not a book change
//
// An order that executes completely gets no Delete message: the execution
// that takes the last share removes it.
//
// Books are keyed by the stock locate code, which ITCH puts in every message
// header (a 16-bit per-day index announced by the Stock Directory 'R'
// message), so finding the book is an array index, never a symbol lookup.
//
// Sizing: lob::OrderBook has a fixed-capacity order pool. A real day has
// thousands of symbols whose peak live-order counts differ by orders of
// magnitude, so the replay tool first scans the file (scanPlan) to find each
// symbol's peak number of live orders and sizes each book to that. A book
// that still fills up rejects the add; that is counted in Stats::rejected.

#include "itch/itch.hpp"
#include "itch/order_map.hpp"
#include "lob/order_book.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <vector>

namespace itch {

inline constexpr std::size_t kLocates = 1u << 16;

// Per-locate book capacity (0 = do not build a book for this symbol) and the
// total number of live orders the reference map must hold.
struct Plan {
  std::vector<std::uint32_t> capacity = std::vector<std::uint32_t>(kLocates);
  std::size_t maxLiveOrders = 0;

  // Books of `perBook` orders for locates 1..locates (tests).
  static Plan uniform(std::uint16_t locates, std::uint32_t perBook,
                      std::size_t maxLive) {
    Plan p;
    std::fill_n(p.capacity.begin() + 1, locates, perBook);
    p.maxLiveOrders = maxLive;
    return p;
  }

  // Keeps books only for the `n` locates with the highest `activity`.
  void keepTop(std::size_t n, const std::vector<std::uint64_t> &activity) {
    std::vector<std::uint32_t> order(kLocates);
    std::iota(order.begin(), order.end(), 0u);
    std::stable_sort(order.begin(), order.end(),
                     [&](auto a, auto b) { return activity[a] > activity[b]; });
    for (std::size_t i = std::min(n, order.size()); i < order.size(); ++i)
      capacity[order[i]] = 0;
  }
};

// First pass over the data: tracks every order's locate and remaining shares
// to find each locate's peak live-order count. Not timed.
struct PlanScan {
  OrderMap<std::uint64_t> live{1u << 16}; // grows as needed
  std::vector<std::uint32_t> now = std::vector<std::uint32_t>(kLocates);
  std::vector<std::uint32_t> peak = std::vector<std::uint32_t>(kLocates);
  std::vector<std::uint64_t> adds = std::vector<std::uint64_t>(kLocates);
  std::size_t peakTotal = 0; // most orders live at once, all symbols

  // Turns the scan into a plan, keeping only the `symbols` most active
  // locates (by add count) when symbols > 0.
  Plan plan(std::size_t symbols = 0) const {
    Plan p;
    p.capacity = peak;
    if (symbols > 0)
      p.keepTop(symbols, adds);
    std::size_t sum = 0;
    for (std::uint32_t c : p.capacity)
      sum += c;
    p.maxLiveOrders = std::min(sum, peakTotal);
    return p;
  }

  // value = locate << 32 | remaining shares
  void add(std::uint16_t loc, std::uint64_t ref, std::uint32_t shares) {
    if (live.full())
      live.grow();
    if (shares == 0 || !live.insert(ref, std::uint64_t{loc} << 32 | shares))
      return;
    ++adds[loc];
    peak[loc] = std::max(peak[loc], ++now[loc]);
    peakTotal = std::max(peakTotal, live.size());
  }
  void remove(std::uint64_t ref) {
    if (std::uint64_t *v = live.find(ref)) {
      --now[*v >> 32];
      live.erase(ref);
    }
  }
  void shrink(std::uint64_t ref, std::uint32_t shares) {
    std::uint64_t *v = live.find(ref);
    if (!v)
      return;
    if (shares >= static_cast<std::uint32_t>(*v))
      return remove(ref);
    *v -= shares;
  }

  void onAddOrder(const AddOrder &m) { add(m.h.locate, m.ref, m.shares); }
  void onOrderExecuted(const OrderExecuted &m) { shrink(m.ref, m.shares); }
  void onOrderExecutedWithPrice(const OrderExecutedWithPrice &m) {
    shrink(m.ref, m.shares);
  }
  void onOrderCancel(const OrderCancel &m) { shrink(m.ref, m.shares); }
  void onOrderDelete(const OrderDelete &m) { remove(m.ref); }
  void onOrderReplace(const OrderReplace &m) {
    if (!live.find(m.oldRef))
      return;
    remove(m.oldRef);
    add(m.h.locate, m.newRef, m.shares);
  }
};

struct Bbo {
  lob::Price bid = 0; // 0 = no bids
  lob::Price ask = 0; // 0 = no asks
  bool operator==(const Bbo &) const = default;
};

struct Stats {
  std::array<std::uint64_t, 256> byType{};
  std::uint64_t untracked = 0;    // order messages for locates without a book
  std::uint64_t unknownRef = 0;   // E/C/X/D/U for a reference we do not hold
  std::uint64_t duplicateRef = 0; // add/replace reusing a live reference
  std::uint64_t overfill = 0;     // E/C/X for more shares than remain
  std::uint64_t rejected = 0;     // book refused the add (full, zero qty/price)
  std::uint64_t bboChanges = 0;   // messages that moved a book's best bid/ask
  std::uint64_t executedShares = 0;
  std::uint64_t total() const {
    return std::accumulate(byType.begin(), byType.end(), std::uint64_t{0});
  }
  bool operator==(const Stats &) const = default;
};

class BookBuilder {
  // Where an order lives: the id its book returned, and the book's locate,
  // checked on every lookup so a message naming another symbol's order
  // (a corrupt feed) can never touch the wrong book.
  struct Entry {
    lob::OrderId id;
    std::uint16_t locate;
  };

public:
  using Book = lob::OrderBook<>;

  explicit BookBuilder(const Plan &plan)
      : refs_(plan.maxLiveOrders), books_(kLocates), bbo_(kLocates) {
    for (std::size_t loc = 0; loc < kLocates; ++loc)
      if (plan.capacity[loc] > 0)
        books_[loc] = std::make_unique<Book>(plan.capacity[loc]);
  }

  // ---- ITCH handler interface (called by itch::Reader) --------------------
  void onSystemEvent(const SystemEvent &m) { count(m.h.type); }
  void onStockDirectory(const StockDirectory &m) {
    count(m.h.type);
    std::copy_n(m.stock, 8, names_[m.h.locate].begin());
  }
  void onTrade(const Trade &m) { count(m.h.type); }
  void onOther(char type, const std::uint8_t *, std::size_t) { count(type); }

  void onAddOrder(const AddOrder &m) {
    count(m.h.type);
    if (Book *b = book(m.h.locate))
      add(*b, m.h.locate, m.ref,
          m.side == 'B' ? lob::Side::Buy : lob::Side::Sell, m.price, m.shares);
  }

  void onOrderExecuted(const OrderExecuted &m) {
    count(m.h.type);
    if (Book *b = book(m.h.locate))
      execute(*b, m.h.locate, m.ref, m.shares);
  }

  void onOrderExecutedWithPrice(const OrderExecutedWithPrice &m) {
    count(m.h.type);
    if (Book *b = book(m.h.locate))
      execute(*b, m.h.locate, m.ref, m.shares);
  }

  void onOrderCancel(const OrderCancel &m) {
    count(m.h.type);
    if (Book *b = book(m.h.locate))
      shrink(*b, m.h.locate, m.ref, m.shares);
  }

  void onOrderDelete(const OrderDelete &m) {
    count(m.h.type);
    Book *b = book(m.h.locate);
    if (!b)
      return;
    const Entry *e = entry(m.h.locate, m.ref);
    if (!e) {
      ++stats_.unknownRef;
      return;
    }
    b->cancel(e->id, kTrader);
    refs_.erase(m.ref);
    updateBbo(*b, m.h.locate);
  }

  void onOrderReplace(const OrderReplace &m) {
    count(m.h.type);
    Book *b = book(m.h.locate);
    if (!b)
      return;
    const Entry *e = entry(m.h.locate, m.oldRef);
    const lob::Order *old = e ? b->find(e->id) : nullptr;
    if (!old) {
      // Without the original we do not know the side, so the new order
      // cannot be placed either.
      ++stats_.unknownRef;
      return;
    }
    // The spec says the original order is gone after a U whatever happens to
    // the new one, so it is removed first; add() then counts a colliding
    // new reference as a duplicate.
    const lob::Side side = old->side; // read before cancel frees the slot
    b->cancel(e->id, kTrader);
    refs_.erase(m.oldRef);
    add(*b, m.h.locate, m.newRef, side, m.price, m.shares);
  }

  // ---- inspection --------------------------------------------------------
  const Stats &stats() const noexcept { return stats_; }
  const Book *bookFor(std::uint16_t locate) const noexcept {
    return books_[locate].get();
  }
  Bbo bbo(std::uint16_t locate) const noexcept { return bbo_[locate]; }
  const std::array<char, 8> &name(std::uint16_t locate) const noexcept {
    return names_[locate];
  }
  // The resting order for a reference number, or nullptr.
  const lob::Order *order(std::uint16_t locate, std::uint64_t ref) noexcept {
    const Book *b = bookFor(locate);
    const Entry *e = entry(locate, ref);
    return b && e ? b->find(e->id) : nullptr;
  }
  std::size_t liveOrders() const noexcept { return refs_.size(); }

private:
  // All mirrored orders belong to one synthetic trader: ownership checks in
  // lob::OrderBook::cancel always pass, and rest() never matches anyway.
  static constexpr lob::TraderId kTrader = 0;

  void count(char type) noexcept {
    ++stats_.byType[static_cast<std::uint8_t>(type)];
  }

  const Entry *entry(std::uint16_t locate, std::uint64_t ref) noexcept {
    const Entry *e = refs_.find(ref);
    return e && e->locate == locate ? e : nullptr;
  }

  Book *book(std::uint16_t locate) noexcept {
    Book *b = books_[locate].get();
    if (!b) [[unlikely]]
      ++stats_.untracked;
    return b;
  }

  void add(Book &b, std::uint16_t locate, std::uint64_t ref, lob::Side side,
           std::uint32_t price, std::uint32_t shares) {
    if (ref == 0 || refs_.find(ref)) {
      ++stats_.duplicateRef;
      return;
    }
    const lob::ExecutionReport r =
        b.rest({kTrader, side, lob::OrderType::Limit, lob::TimeInForce::GTC,
                lob::Price{price}, lob::Qty{shares}});
    if (r.status != lob::OrderStatus::Resting ||
        !refs_.insert(ref, Entry{r.id, locate})) {
      if (r.status == lob::OrderStatus::Resting)
        b.cancel(r.id, kTrader); // map full: keep book and map consistent
      ++stats_.rejected;
      return;
    }
    updateBbo(b, locate);
  }

  void execute(Book &b, std::uint16_t locate, std::uint64_t ref,
               std::uint32_t shares) {
    stats_.executedShares += shrink(b, locate, ref, shares);
  }

  // Takes `shares` off an order; removes it (and its map entry) at zero.
  // More shares than remain is a feed inconsistency: counted, and the order
  // is removed, since the exchange clearly no longer has it resting.
  // Returns the shares actually taken off the book.
  std::uint32_t shrink(Book &b, std::uint16_t locate, std::uint64_t ref,
                       std::uint32_t shares) {
    const Entry *e = entry(locate, ref);
    const lob::Order *o = e ? b.find(e->id) : nullptr;
    if (!o) {
      ++stats_.unknownRef;
      return 0;
    }
    if (shares > o->remaining) {
      ++stats_.overfill;
      shares = static_cast<std::uint32_t>(o->remaining);
    }
    if (shares == 0)
      return 0;
    if (b.reduce(e->id, shares).status == lob::OrderStatus::Cancelled)
      refs_.erase(ref);
    updateBbo(b, locate);
    return shares;
  }

  // Best bid/offer is O(1) on lob::OrderBook (best level is the back of a
  // sorted vector); we cache it per locate to count top-of-book changes,
  // which is what a strategy downstream of a feed handler reacts to.
  void updateBbo(const Book &b, std::uint16_t locate) noexcept {
    const Bbo now{b.bestBid().value_or(0), b.bestAsk().value_or(0)};
    if (now != bbo_[locate]) {
      bbo_[locate] = now;
      ++stats_.bboChanges;
    }
  }

  OrderMap<Entry> refs_;
  std::vector<std::unique_ptr<Book>> books_;
  std::vector<Bbo> bbo_;
  std::vector<std::array<char, 8>> names_ =
      std::vector<std::array<char, 8>>(kLocates);
  Stats stats_;
};

}
