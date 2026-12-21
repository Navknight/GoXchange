#pragma once

// Pre-trade risk checks for one account.
//
// Every new order and every replace passes through check() before it may
// reach the matching engine. The checks are those SEC Rule 15c3-5 asks a
// broker with market access to run (size, price and credit limits) plus an
// order-rate throttle and a kill switch. They run on the session thread, in
// line with the order, so they cost the order latency: everything here is
// integer arithmetic on a few cache lines, no allocation, no locks.
//
// Exposure is counted worst case and reserved when the order is accepted:
// an open buy counts as if it will fill completely, so two orders sent back
// to back cannot both squeeze under a limit before either is filled. For a
// symbol with position P and open buy and sell quantities B and S, a fill can
// only move P inside [P - S, P + B]; keeping both ends within the limit keeps
// every possible position within it.
//
// Order of checks (the first failure is reported): kill switch, validity
// (side, size, price, symbol), max order size, max notional, price collar,
// per-symbol position, total position, order rate. The rate token is spent
// last, so an order rejected for another reason does not use up the rate.

#include "gw/ouch.hpp"
#include "lob/types.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace gw {

// Reject reasons. Values below 0x0100 are OUCH 5.0 Appendix C codes; the
// spec has no code for a kill switch or a per-symbol position limit, so those
// two use gateway-local values above it.
enum class Reject : std::uint16_t {
  None = 0,
  QuoteUnavailable = 0x0001, // no reference price for the collar
  InvalidSide = 0x0009,
  ProcessingError = 0x000A, // engine refused (book full) or table full
  Other = 0x000F,           // unsupported time in force
  InvalidQuantity = 0x0013,
  ReplaceNotAllowed = 0x0015, // a replace is already in flight
  InvalidSymbol = 0x0017,
  InvalidPrice = 0x001D,
  TotalPosition = 0x0020, // "Risk: Aggregate Exposure Exceeded"
  FatFinger = 0x0026,     // "Risk: Fat Finger": outside the price collar
  RateLimit = 0x0029,     // "Risk: Port Message Rate Restriction"
  MarketOrder = 0x002C,   // "Risk: Market Order Not Allowed"
  OrderNotional = 0x0030, // "Risk: Single Order Notional Exceeded"
  OrderSize = 0x0031,     // "Risk: Max Quantity Exceeded"
  KillSwitch = 0x0101,    // gateway-local
  SymbolPosition = 0x0102, // gateway-local
};

inline const char *rejectName(std::uint16_t code) noexcept {
  switch (static_cast<Reject>(code)) {
  case Reject::None:
    return "none";
  case Reject::QuoteUnavailable:
    return "no reference price";
  case Reject::InvalidSide:
    return "invalid side";
  case Reject::ProcessingError:
    return "processing error";
  case Reject::Other:
    return "unsupported time in force";
  case Reject::InvalidQuantity:
    return "invalid quantity";
  case Reject::ReplaceNotAllowed:
    return "replace already in flight";
  case Reject::InvalidSymbol:
    return "invalid symbol";
  case Reject::InvalidPrice:
    return "invalid price";
  case Reject::TotalPosition:
    return "total position limit";
  case Reject::FatFinger:
    return "fat finger (price collar)";
  case Reject::RateLimit:
    return "order rate limit";
  case Reject::MarketOrder:
    return "market order not allowed";
  case Reject::OrderNotional:
    return "max notional";
  case Reject::OrderSize:
    return "max order size";
  case Reject::KillSwitch:
    return "kill switch";
  case Reject::SymbolPosition:
    return "symbol position limit";
  }
  return "unknown";
}

struct RiskLimits {
  std::uint32_t maxOrderQty = 5'000;
  // Price units times shares: $500,000 is 500,000 * 10,000.
  std::int64_t maxNotional = 500'000LL * 10'000;
  std::uint32_t collarBps = 500; // within 5% of the reference price
  std::int64_t maxSymbolPosition = 10'000; // shares, worst case, long or short
  std::int64_t maxTotalPosition = 25'000;  // sum over symbols of the above
  std::uint32_t ratePerSec = 50;           // token bucket refill
  std::uint32_t burst = 20;                // token bucket size
};

// Token bucket in integer nano-tokens: one order costs 1e9, the bucket gains
// `ratePerSec` nano-tokens per nanosecond and holds at most burst * 1e9.
// Integers keep it exact and deterministic in tests.
class TokenBucket {
public:
  static constexpr std::int64_t kToken = 1'000'000'000;

  void configure(std::uint32_t ratePerSec, std::uint32_t burst,
                 std::uint64_t now) noexcept {
    rate_ = ratePerSec;
    cap_ = static_cast<std::int64_t>(burst) * kToken;
    tokens_ = cap_;
    last_ = now;
  }

  bool tryTake(std::uint64_t now) noexcept {
    refill(now);
    if (tokens_ < kToken)
      return false;
    tokens_ -= kToken;
    return true;
  }

  // Whether a token is available, without spending it.
  bool available(std::uint64_t now) noexcept {
    refill(now);
    return tokens_ >= kToken;
  }

  std::int64_t tokens() const noexcept { return tokens_; }

private:
  void refill(std::uint64_t now) noexcept {
    if (now <= last_)
      return;
    const std::uint64_t elapsed = now - last_;
#if GW_BUG == 3
    // Injected bug: refill without moving the clock forward, so the same
    // elapsed time is credited again on every call.
#else
    last_ = now;
#endif
    // Cap first: elapsed * rate could overflow after a long idle period.
    if (rate_ == 0)
      return;
    const std::uint64_t full = static_cast<std::uint64_t>(cap_) / rate_ + 1;
    tokens_ = elapsed >= full
                  ? cap_
                  : std::min<std::int64_t>(
                        cap_, tokens_ + static_cast<std::int64_t>(elapsed * rate_));
  }

  std::uint64_t rate_ = 0;
  std::int64_t cap_ = 0;
  std::int64_t tokens_ = 0;
  std::uint64_t last_ = 0;
};

struct Exposure {
  std::int64_t position = 0; // filled shares, + long, - short
  std::int64_t openBuy = 0;  // reserved by live buy orders
  std::int64_t openSell = 0; // reserved by live sell orders
  // The larger distance from flat that fills could reach.
  std::int64_t worst() const noexcept {
    return std::max(std::abs(position + openBuy), std::abs(position - openSell));
  }
};

// The terms being checked: a new order, or the new terms of a replace with
// `extra` the shares it adds to what the order already reserves.
struct OrderTerms {
  std::uint16_t symbol;
  lob::Side side;
  std::uint32_t quantity; // total size of the order
  std::uint64_t price;
  std::int64_t extra; // new exposure to reserve (whole size for a new order)
};

class RiskState {
public:
  RiskState() = default;
  RiskState(const RiskLimits &limits, std::vector<std::uint64_t> refPrices,
            std::uint64_t now)
      : limits_(limits), ref_(std::move(refPrices)), sym_(ref_.size()) {
    bucket_.configure(limits.ratePerSec, limits.burst, now);
  }

  const RiskLimits &limits() const noexcept { return limits_; }
  const Exposure &exposure(std::uint16_t s) const noexcept { return sym_[s]; }
  std::int64_t totalWorst() const noexcept { return total_; }
  std::size_t symbols() const noexcept { return sym_.size(); }

  // Size, notional, collar, position and rate for orders that already passed
  // the kill switch and validity checks. On success the exposure is reserved
  // and a rate token spent; on failure nothing changes.
  Reject check(const OrderTerms &o, std::uint64_t now) noexcept {
    const RiskLimits &l = limits_;
    if (o.quantity > l.maxOrderQty)
      return Reject::OrderSize;
    // price < 2e9 and quantity < 1e6, so the product fits in 63 bits.
    if (static_cast<std::int64_t>(o.price) * o.quantity > l.maxNotional)
      return Reject::OrderNotional;
    const std::uint64_t ref = ref_[o.symbol];
    if (ref == 0)
      return Reject::QuoteUnavailable;
    const std::uint64_t diff = o.price > ref ? o.price - ref : ref - o.price;
    if (diff * 10'000 > static_cast<std::uint64_t>(l.collarBps) * ref)
      return Reject::FatFinger;

    Exposure e = sym_[o.symbol];
    (o.side == lob::Side::Buy ? e.openBuy : e.openSell) += o.extra;
    const std::int64_t worst = e.worst();
#if GW_BUG == 1
    // Injected bug: off by one, an order that lands exactly on the limit is
    // rejected.
    if (o.extra > 0 && worst >= l.maxSymbolPosition)
#else
    if (o.extra > 0 && worst > l.maxSymbolPosition)
#endif
      return Reject::SymbolPosition;
    const std::int64_t total = total_ - sym_[o.symbol].worst() + worst;
    if (o.extra > 0 && total > l.maxTotalPosition)
      return Reject::TotalPosition;
    if (!bucket_.tryTake(now))
      return Reject::RateLimit;
    sym_[o.symbol] = e;
    total_ = total;
    return Reject::None;
  }

  // Bookkeeping driven by the engine's responses.
  void fill(std::uint16_t s, lob::Side side, std::int64_t qty) noexcept {
    update(s, [&](Exposure &e) {
      if (side == lob::Side::Buy) {
        e.position += qty;
        e.openBuy -= qty;
      } else {
        e.position -= qty;
        e.openSell -= qty;
      }
    });
  }
  // Positive releases reserved shares, negative reserves more.
  void release(std::uint16_t s, lob::Side side, std::int64_t qty) noexcept {
    update(s, [&](Exposure &e) {
      (side == lob::Side::Buy ? e.openBuy : e.openSell) -= qty;
    });
  }

  TokenBucket &bucket() noexcept { return bucket_; }

private:
  template <typename F> void update(std::uint16_t s, F f) noexcept {
    Exposure &e = sym_[s];
    total_ -= e.worst();
    f(e);
    total_ += e.worst();
  }

  RiskLimits limits_{};
  std::vector<std::uint64_t> ref_;
  std::vector<Exposure> sym_;
  std::int64_t total_ = 0;
  TokenBucket bucket_;
};

}
