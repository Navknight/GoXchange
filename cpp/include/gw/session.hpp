#pragma once

// One OUCH account: its orders, its risk state and its outbound journal.
// It knows nothing about sockets. The gateway's session thread feeds it the
// OUCH messages it reads and the engine events for this account, and sends
// what appears in the journal.
//
// Outbound messages are written once, into the journal, a ring of fixed-size
// slots indexed by sequence number. Sending is "copy every slot from the last
// sequence sent up to the newest", and recovery after a reconnect is the same
// loop started from the sequence number the client asks for. The ring holds
// the last `journalSlots` messages; older ones cannot be replayed.
//
// Inbound rules from the OUCH spec: UserRefNum must be strictly increasing
// per account, and a message whose UserRefNum is not above the last one is a
// retransmission and is ignored, so a client can always resend safely. A
// cancel or replace for an order that is not live is ignored too.

#include "gw/exchange.hpp"
#include "gw/ouch.hpp"
#include "gw/risk.hpp"
#include "itch/order_map.hpp"

#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gw {

struct SymbolConfig {
  std::string name;
  std::uint64_t refPrice; // 4 implied decimals
};

class Journal {
public:
  static constexpr std::size_t kSlot = 72; // 1 length byte + up to 71 bytes
  static_assert(ouch::len::MaxOutbound < kSlot);

  explicit Journal(std::size_t slots)
      : mask_(std::bit_ceil(slots < 2 ? std::size_t{2} : slots) - 1),
        ring_((mask_ + 1) * kSlot) {}

  // Returns where to write the next message; commit() with its length.
  std::uint8_t *reserve() noexcept { return &ring_[(next_ & mask_) * kSlot + 1]; }
  void commit(std::size_t n) noexcept {
    ring_[(next_ & mask_) * kSlot] = static_cast<std::uint8_t>(n);
    ++next_;
  }

  std::uint64_t nextSeq() const noexcept { return next_; } // first is 1
  // Oldest sequence number still in the ring.
  std::uint64_t oldest() const noexcept {
    return next_ > capacity() ? next_ - capacity() : 1;
  }
  std::size_t capacity() const noexcept { return mask_ + 1; }

  const std::uint8_t *at(std::uint64_t seq, std::size_t &n) const noexcept {
    const std::uint8_t *s = &ring_[(seq & mask_) * kSlot];
    n = s[0];
    return s + 1;
  }

private:
  std::size_t mask_;
  std::vector<std::uint8_t> ring_;
  std::uint64_t next_ = 1;
};

struct AccountStats {
  std::uint64_t entered = 0, accepted = 0, rejected = 0, executed = 0,
                canceled = 0, replaced = 0, ignored = 0;
};

class Account {
public:
  struct Config {
    std::uint16_t id = 0;
    std::string username, password;
    RiskLimits limits;
    bool riskEnabled = true;
    std::uint32_t maxOrders = 1u << 16; // live orders at once
    std::size_t journalSlots = 1u << 18;
  };

  Account(const Config &cfg, const std::vector<SymbolConfig> &symbols,
          std::uint64_t now)
      : cfg_(cfg), risk_(cfg.limits, refPrices(symbols), now),
        orders_(cfg.maxOrders), byRef_(cfg.maxOrders * 2), journal_(cfg.journalSlots) {
    for (const SymbolConfig &s : symbols)
      symbolKeys_.push_back(symbolKey(s.name));
    free_.reserve(cfg.maxOrders);
    for (std::uint32_t h = cfg.maxOrders; h-- > 0;)
      free_.push_back(h);
  }

  const Config &config() const noexcept { return cfg_; }
  Journal &journal() noexcept { return journal_; }
  const RiskState &risk() const noexcept { return risk_; }
  const AccountStats &stats() const noexcept { return stats_; }
  bool killed() const noexcept { return userKill_ || globalKill_; }
  std::size_t liveOrders() const noexcept { return cfg_.maxOrders - free_.size(); }
  void setClockOffset(std::uint64_t ns) noexcept { todOffset_ = ns; }

  // One OUCH message from the client. Returns the decode status; anything
  // but Ok/Unknown is a malformed message and the caller drops the client.
  // `send` is callable as send(const Command &).
  template <typename Send>
  ouch::Decode onMessage(const std::uint8_t *m, std::size_t n,
                         std::uint64_t now, Send &send) {
    Inbound<Send> in{this, now, send};
    const ouch::Decode d = ouch::decodeInbound(m, n, in);
    if (d == ouch::Decode::Unknown)
      ++stats_.ignored;
    return d;
  }

  // One engine event for this account.
  void onEvent(const Event &e, std::uint64_t now) {
    Order &o = orders_[e.handle];
    const std::uint64_t ts = tod(now);
    switch (e.type) {
    case Event::Type::Accepted: {
      ++stats_.accepted;
      ouch::Accepted a{ts,          o.userRef, o.sideCode, o.quantity,
                       symbolKeys_[o.symbol], o.price, o.tif, o.display,
                       e.ref,       o.capacity, o.iso,     o.crossType,
                       'L',         o.clOrdId};
      journal_.commit(ouch::encodeAccepted(journal_.reserve(), a));
      break;
    }
    case Event::Type::Replaced: {
      ++stats_.replaced;
      const std::uint32_t orig = o.userRef;
      byRef_.erase(orig);
      o.userRef = o.pendingRef;
      o.pendingRef = 0;
      o.quantity = o.pendingQty;
      o.price = o.pendingPrice;
      std::memcpy(o.clOrdId, o.pendingClOrdId, 14);
      // The order now has `leaves` open; settle the reservation to it.
      reserve(o, static_cast<std::int64_t>(e.leaves) - o.reserved);
      ouch::Replaced r{ts,        orig,     o.userRef, o.sideCode, e.leaves,
                       symbolKeys_[o.symbol], o.price, o.tif,  o.display,
                       e.ref,     o.capacity, o.iso,   o.crossType,
                       'L',       o.clOrdId};
      journal_.commit(ouch::encodeReplaced(journal_.reserve(), r));
      break;
    }
    case Event::Type::Executed:
      ++stats_.executed;
      o.executed += e.quantity;
      o.reserved -= e.quantity;
      if (cfg_.riskEnabled)
        risk_.fill(o.symbol, o.side, e.quantity);
      journal_.commit(ouch::encodeExecuted(journal_.reserve(), ts, o.userRef,
                                           e.quantity, e.price, e.code, e.ref));
      if (e.leaves == 0)
        retire(e.handle);
      break;
    case Event::Type::Canceled:
      ++stats_.canceled;
      reserve(o, -static_cast<std::int64_t>(e.quantity));
      journal_.commit(ouch::encodeCanceled(journal_.reserve(), ts, o.userRef,
                                           e.quantity, e.code));
      if (e.leaves == 0)
        retire(e.handle);
      break;
    case Event::Type::Rejected:
      ++stats_.rejected;
      journal_.commit(ouch::encodeRejected(journal_.reserve(), ts, o.userRef,
                                           e.reject, o.clOrdId));
      retire(e.handle);
      break;
    }
  }

  // Kill switch: cancel every live order and reject new ones until released.
  // `global` is the gateway-wide switch, otherwise the account's own.
  template <typename Send>
  void kill(bool on, bool global, char reason, Send &send) {
    const bool was = killed();
    (global ? globalKill_ : userKill_) = on;
    if (on && !was)
      cancelAll(reason, send);
  }

  // Cancels every live order (kill switch, client disconnect).
  template <typename Send> void cancelAll(char reason, Send &send) {
#if GW_BUG == 2
    // Injected bug: the kill switch blocks new orders but leaves resting
    // orders in the book.
    (void)reason;
    (void)send;
    return;
#endif
    for (std::uint32_t h = 0; h < cfg_.maxOrders; ++h) {
      Order &o = orders_[h];
      if (!o.live || o.cancelSent)
        continue;
      o.cancelSent = true;
      Command c;
      c.type = Command::Type::Cancel;
      c.account = cfg_.id;
      c.symbol = o.symbol;
      c.handle = h;
      c.quantity = 0;
      c.reason = reason;
      send(c);
    }
  }

private:
  struct Order {
    std::uint32_t userRef = 0;
    std::uint32_t pendingRef = 0; // replacement UserRefNum while in flight
    std::uint32_t quantity = 0;   // total liable, executions included
    std::uint32_t executed = 0;
    std::uint32_t pendingQty = 0;
    std::int64_t reserved = 0; // shares counted in the risk exposure
    std::uint64_t price = 0;
    std::uint64_t pendingPrice = 0;
    std::uint16_t symbol = 0;
    lob::Side side = lob::Side::Buy;
    bool live = false;
    bool cancelSent = false;
    char sideCode = 'B', tif = '0', display = 'Y', capacity = 'P', iso = 'N',
         crossType = 'N';
    char clOrdId[14]{};
    char pendingClOrdId[14]{};
  };

  template <typename Send> struct Inbound {
    Account *a;
    std::uint64_t now;
    Send &send;
    void onEnter(const ouch::EnterOrder &x) { a->enter(x, now, send); }
    void onReplace(const ouch::ReplaceOrder &x) { a->replace(x, now, send); }
    void onCancel(const ouch::CancelOrder &x) { a->cancel(x, send); }
    void onToggle(const ouch::OrderEntryToggle &x) { a->toggle(x, now, send); }
    // Account Query: the next UserRefNum, so a client that lost track (a
    // restart) can carry on without its messages being taken for resends.
    void onQuery() {
      a->journal_.commit(ouch::encodeQueryResponse(a->journal_.reserve(),
                                                   a->tod(now), a->lastRef_ + 1));
    }
  };

  static std::vector<std::uint64_t>
  refPrices(const std::vector<SymbolConfig> &symbols) {
    std::vector<std::uint64_t> v;
    for (const SymbolConfig &s : symbols)
      v.push_back(s.refPrice);
    return v;
  }

  std::uint64_t tod(std::uint64_t now) const noexcept {
    return (now + todOffset_) % 86'400'000'000'000ull;
  }

  // Strictly increasing UserRefNum; anything else is a resend, ignored.
  bool fresh(std::uint32_t ref) noexcept {
    if (ref <= lastRef_) {
      ++stats_.ignored;
      return false;
    }
    lastRef_ = ref;
    return true;
  }

  int findSymbol(const char *sym) const noexcept {
    const std::uint64_t k = symbolKeyAt(sym);
    for (std::size_t i = 0; i < symbolKeys_.size(); ++i)
      if (symbolKeys_[i] == k)
        return static_cast<int>(i);
    return -1;
  }

  void rejectNow(std::uint32_t ref, Reject why, const char *clOrdId,
                 std::uint64_t now) {
    ++stats_.rejected;
    journal_.commit(ouch::encodeRejected(journal_.reserve(), tod(now), ref,
                                         static_cast<std::uint16_t>(why),
                                         clOrdId));
  }

  // Validity checks shared by enter and replace.
  static Reject validate(std::uint32_t qty, std::uint64_t price,
                         char tif) noexcept {
    if (qty == 0 || qty > ouch::kMaxShares)
      return Reject::InvalidQuantity;
    if (price == ouch::kMarketPrice || price == ouch::kMarketPriceAlt)
      return Reject::MarketOrder;
    if (price == 0 || price > ouch::kMaxPrice)
      return Reject::InvalidPrice;
    if (tif != ouch::tif::Day && tif != ouch::tif::Ioc)
      return Reject::Other;
    return Reject::None;
  }

  template <typename Send>
  void enter(const ouch::EnterOrder &x, std::uint64_t now, Send &send) {
    if (!fresh(x.userRef))
      return;
    ++stats_.entered;
    const lob::Side side = x.side == 'B' ? lob::Side::Buy : lob::Side::Sell;
    int sym = -1;
    Reject why = Reject::None;
    if (killed())
      why = Reject::KillSwitch;
    else if (x.side != 'B' && x.side != 'S' && x.side != 'T' && x.side != 'E')
      why = Reject::InvalidSide;
    else if ((why = validate(x.quantity, x.price, x.tif)) != Reject::None) {
    } else if ((sym = findSymbol(x.symbol)) < 0)
      why = Reject::InvalidSymbol;
    else if (free_.empty())
      why = Reject::ProcessingError;
    else if (cfg_.riskEnabled)
      why = risk_.check({static_cast<std::uint16_t>(sym), side, x.quantity,
                         x.price, x.quantity},
                        now);
    if (why != Reject::None)
      return rejectNow(x.userRef, why, x.clOrdId, now);

    const std::uint32_t h = free_.back();
    free_.pop_back();
    Order &o = orders_[h];
    o = Order{};
    o.userRef = x.userRef;
    o.quantity = x.quantity;
    o.reserved = x.quantity;
    o.price = x.price;
    o.symbol = static_cast<std::uint16_t>(sym);
    o.side = side;
    o.live = true;
    o.sideCode = x.side;
    o.tif = x.tif;
    o.display = x.display;
    o.capacity = x.capacity;
    o.iso = x.iso;
    o.crossType = x.crossType;
    std::memcpy(o.clOrdId, x.clOrdId, 14);
    byRef_.insert(x.userRef, h);

    Command c;
    c.type = Command::Type::Enter;
    c.side = side;
    c.ioc = x.tif == ouch::tif::Ioc;
    c.account = cfg_.id;
    c.symbol = o.symbol;
    c.handle = h;
    c.quantity = x.quantity;
    c.price = x.price;
    c.t0 = now;
    send(c);
  }

  template <typename Send>
  void replace(const ouch::ReplaceOrder &x, std::uint64_t now, Send &send) {
    const std::uint32_t *h = byRef_.find(x.origUserRef);
    if (!h || x.userRef <= lastRef_) { // not live, or a resend: ignore
      ++stats_.ignored;
      return;
    }
    lastRef_ = x.userRef;
    Order &o = orders_[*h];
    Reject why = Reject::None;
    std::int64_t extra = 0;
    if (killed())
      why = Reject::KillSwitch;
    else if (o.pendingRef != 0 || o.cancelSent)
      why = Reject::ReplaceNotAllowed;
    else if ((why = validate(x.quantity, x.price, x.tif)) != Reject::None) {
    } else if (cfg_.riskEnabled) {
      // Reserve only the increase now; a decrease is released when the
      // engine confirms, since until then the old order may still fill.
      const std::int64_t open = std::max<std::int64_t>(
          0, static_cast<std::int64_t>(x.quantity) - o.executed);
      extra = std::max<std::int64_t>(0, open - o.reserved);
      why = risk_.check({o.symbol, o.side, x.quantity, x.price, extra}, now);
    }
    if (why != Reject::None)
      return rejectNow(x.userRef, why, x.clOrdId, now);

    o.reserved += extra;
    o.pendingRef = x.userRef;
    o.pendingQty = x.quantity;
    o.pendingPrice = x.price;
    std::memcpy(o.pendingClOrdId, x.clOrdId, 14);
    byRef_.insert(x.userRef, *h);

    Command c;
    c.type = Command::Type::Replace;
    c.side = o.side;
    c.account = cfg_.id;
    c.symbol = o.symbol;
    c.handle = *h;
    c.quantity = x.quantity;
    c.price = x.price;
    c.t0 = now;
    send(c);
  }

  // Cancels are never blocked: not by the kill switch, not by the rate
  // limit. Pulling orders must always work.
  template <typename Send> void cancel(const ouch::CancelOrder &x, Send &send) {
    const std::uint32_t *h = byRef_.find(x.userRef);
    if (!h) {
      ++stats_.ignored;
      return;
    }
    const Order &o = orders_[*h];
    Command c;
    c.type = Command::Type::Cancel;
    c.account = cfg_.id;
    c.symbol = o.symbol;
    c.handle = *h;
    c.quantity = x.quantity;
    c.reason = ouch::cancel::User;
    send(c);
  }

  template <typename Send>
  void toggle(const ouch::OrderEntryToggle &x, std::uint64_t now, Send &send) {
    if (!fresh(x.userRef))
      return;
    // The response goes first, then the cancels the kill switch causes, so
    // the order is the same whether the engine runs inline or on its thread.
    journal_.commit(ouch::encodeToggleResponse(
        journal_.reserve(), x.type == 'D' ? 'G' : 'K', tod(now), x.userRef,
        x.firm));
    if (x.type == 'D')
      kill(true, false, ouch::cancel::User, send);
    else
      userKill_ = false; // the gateway-wide switch stays until released
  }

  void reserve(Order &o, std::int64_t delta) noexcept {
    o.reserved += delta;
    if (cfg_.riskEnabled)
      risk_.release(o.symbol, o.side, -delta);
  }

  void retire(std::uint32_t h) {
    Order &o = orders_[h];
    if (o.reserved != 0) // whatever is still reserved is no longer at risk
      reserve(o, -o.reserved);
    byRef_.erase(o.userRef);
    if (o.pendingRef)
      byRef_.erase(o.pendingRef);
    o.live = false;
    free_.push_back(h);
  }

  Config cfg_;
  RiskState risk_;
  std::vector<std::uint64_t> symbolKeys_;
  std::vector<Order> orders_;
  std::vector<std::uint32_t> free_;
  itch::OrderMap<std::uint32_t> byRef_;
  Journal journal_;
  std::uint32_t lastRef_ = 0;
  std::uint64_t todOffset_ = 0;
  bool userKill_ = false;
  bool globalKill_ = false;
  AccountStats stats_;
};

}
