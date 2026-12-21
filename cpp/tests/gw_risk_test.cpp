// Every pre-trade check at its boundary, the token bucket, and a property
// test: over millions of random orders, fills, cancels and replaces through
// the account logic and the real matcher, no accepted order ever breaks a
// limit and no position ever exceeds one.

#include "gw/risk.hpp"
#include "gw_inline.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <map>
#include <random>
#include <unordered_map>

using namespace gw;
using lob::Side;

namespace {
constexpr std::uint64_t kSec = 1'000'000'000;
constexpr std::uint64_t kRef = 100'0000; // $100.0000

RiskLimits testLimits() {
  RiskLimits l;
  l.maxOrderQty = 1'000;
  l.maxNotional = 200'000LL * 10'000; // $200,000
  l.collarBps = 500;                 // +-5%: $95.0000 .. $105.0000
  l.maxSymbolPosition = 2'000;
  l.maxTotalPosition = 3'500;
  l.ratePerSec = 1'000;
  l.burst = 1'000;
  return l;
}

RiskState makeState(const RiskLimits &l = testLimits()) {
  return RiskState(l, {kRef, kRef, kRef}, 0);
}

OrderTerms buy(std::uint32_t qty, std::uint64_t price = kRef,
               std::uint16_t sym = 0) {
  return {sym, Side::Buy, qty, price, qty};
}
OrderTerms sell(std::uint32_t qty, std::uint64_t price = kRef,
                std::uint16_t sym = 0) {
  return {sym, Side::Sell, qty, price, qty};
}
} // namespace

TEST(Risk, MaxOrderSizeBoundary) {
  RiskLimits l = testLimits();
  l.maxNotional = 1'000'000LL * 10'000; // out of the way
  RiskState r = makeState(l);
  EXPECT_EQ(r.check(buy(1'000), 0), Reject::None); // exactly the max size
  EXPECT_EQ(r.check(buy(1'001), 0), Reject::OrderSize);
}

TEST(Risk, MaxNotionalBoundary) {
  RiskLimits l = testLimits();
  l.maxOrderQty = 10'000;
  l.maxNotional = 50'000LL * 10'000; // $50,000
  RiskState r = makeState(l);
  // $100 x 500 = $50,000: exactly the limit.
  EXPECT_EQ(r.check(buy(500), 0), Reject::None);
  // One price tick more on the same size is over.
  EXPECT_EQ(r.check(buy(500, kRef + 1), 0), Reject::OrderNotional);
  EXPECT_EQ(r.check(buy(501), 0), Reject::OrderNotional);
}

TEST(Risk, PriceCollarBoundary) {
  RiskState r = makeState();
  EXPECT_EQ(r.check(buy(1, 105'0000), 0), Reject::None);
  EXPECT_EQ(r.check(buy(1, 105'0001), 0), Reject::FatFinger);
  EXPECT_EQ(r.check(sell(1, 95'0000), 0), Reject::None);
  EXPECT_EQ(r.check(sell(1, 94'9999), 0), Reject::FatFinger);
}

TEST(Risk, NoReferencePriceFailsClosed) {
  RiskState r(testLimits(), {0}, 0);
  EXPECT_EQ(r.check(buy(1), 0), Reject::QuoteUnavailable);
}

TEST(Risk, SymbolPositionBoundaryBothSides) {
  RiskState r = makeState();
  ASSERT_EQ(r.check(buy(1'000), 0), Reject::None);
  ASSERT_EQ(r.check(buy(1'000), 0), Reject::None); // exactly 2,000 worst case
  EXPECT_EQ(r.check(buy(1), 0), Reject::SymbolPosition);
  EXPECT_EQ(r.exposure(0).openBuy, 2'000);
  // Open buys do not offset sells: a sell's worst case is all buys
  // cancelled and the sell filled.
  ASSERT_EQ(r.check(sell(1'000), 0), Reject::None);
  ASSERT_EQ(r.check(sell(1'000), 0), Reject::None);
  EXPECT_EQ(r.check(sell(1), 0), Reject::SymbolPosition);
}

TEST(Risk, FillsAndReleasesMoveExposure) {
  RiskState r = makeState();
  ASSERT_EQ(r.check(buy(1'000), 0), Reject::None);
  r.fill(0, Side::Buy, 600);
  EXPECT_EQ(r.exposure(0).position, 600);
  EXPECT_EQ(r.exposure(0).openBuy, 400);
  r.release(0, Side::Buy, 400); // rest cancelled
  EXPECT_EQ(r.exposure(0).openBuy, 0);
  EXPECT_EQ(r.totalWorst(), 600);
  // Position 600: buying 1,400 more reaches 2,000 exactly.
  EXPECT_EQ(r.check(buy(1'000), 0), Reject::None);
  EXPECT_EQ(r.check(buy(400), 0), Reject::None);
  EXPECT_EQ(r.check(buy(1), 0), Reject::SymbolPosition);
  // Selling against a long position is allowed up to 2,000 short worst case.
  EXPECT_EQ(r.check(sell(1'000), 0), Reject::None);
}

TEST(Risk, TotalPositionBoundary) {
  RiskState r = makeState();
  ASSERT_EQ(r.check(buy(1'000, kRef, 0), 0), Reject::None);
  ASSERT_EQ(r.check(buy(1'000, kRef, 0), 0), Reject::None);
  ASSERT_EQ(r.check(sell(1'000, kRef, 1), 0), Reject::None);
  ASSERT_EQ(r.check(buy(500, kRef, 2), 0), Reject::None); // total 3,500
  EXPECT_EQ(r.totalWorst(), 3'500);
  EXPECT_EQ(r.check(buy(1, kRef, 2), 0), Reject::TotalPosition);
  EXPECT_EQ(r.check(sell(1, kRef, 1), 0), Reject::TotalPosition);
}

TEST(Risk, FailedCheckChangesNothing) {
  RiskState r = makeState();
  ASSERT_EQ(r.check(buy(1'000), 0), Reject::None);
  ASSERT_EQ(r.check(buy(1'000), 0), Reject::None);
  const std::int64_t tokens = r.bucket().tokens();
  EXPECT_EQ(r.check(buy(1), 0), Reject::SymbolPosition);
  EXPECT_EQ(r.exposure(0).openBuy, 2'000);
  EXPECT_EQ(r.bucket().tokens(), tokens); // no rate token spent
}

TEST(TokenBucket, BurstThenRefill) {
  TokenBucket b;
  b.configure(10, 5, 0); // 10 per second, burst 5
  for (int i = 0; i < 5; ++i)
    EXPECT_TRUE(b.tryTake(0)) << i;
  EXPECT_FALSE(b.tryTake(0));
  EXPECT_FALSE(b.tryTake(kSec / 10 - 1)); // one ns short of a token
  EXPECT_TRUE(b.tryTake(kSec / 10));
  EXPECT_FALSE(b.tryTake(kSec / 10));
  // Polling often must not add up to more than the elapsed time allows.
  int taken = 0;
  for (std::uint64_t t = kSec / 10; t <= kSec / 10 + kSec; t += 1'000'000)
    taken += b.tryTake(t);
  EXPECT_EQ(taken, 10);
}

TEST(TokenBucket, LongIdleCapsAtBurst) {
  TokenBucket b;
  b.configure(1'000'000, 3, 0);
  for (int i = 0; i < 3; ++i)
    ASSERT_TRUE(b.tryTake(0));
  // Years idle: no overflow, just a full bucket.
  const std::uint64_t later = 100ull * 365 * 24 * 3600 * kSec;
  for (int i = 0; i < 3; ++i)
    EXPECT_TRUE(b.tryTake(later)) << i;
  EXPECT_FALSE(b.tryTake(later));
}

TEST(Risk, RateLimitOnlySpentByAcceptedOrders) {
  RiskLimits l = testLimits();
  l.burst = 3;
  l.ratePerSec = 1;
  RiskState r = makeState(l);
  for (int i = 0; i < 100; ++i)
    ASSERT_EQ(r.check(buy(5'000), 0), Reject::OrderSize);
  for (int i = 0; i < 3; ++i)
    EXPECT_EQ(r.check(buy(1), 0), Reject::None) << i;
  EXPECT_EQ(r.check(buy(1), 0), Reject::RateLimit);
  EXPECT_EQ(r.check(buy(1), kSec), Reject::None);
}

// ---- property test -----------------------------------------------------------

namespace {
// Rebuilds what each account was told from its journal alone and checks the
// limits against that, independently of RiskState.
struct Observer {
  struct Live {
    std::uint16_t symbol;
    Side side;
  };
  Observer(const RiskLimits &limits, const std::vector<SymbolConfig> &syms)
      : l(limits) {
    for (const SymbolConfig &s : syms)
      symbols.push_back(symbolKey(s.name));
    orders.reserve(1u << 21);
  }
  RiskLimits l;
  std::vector<std::uint64_t> symbols; // keys
  std::unordered_map<std::uint32_t, Live> orders;
  std::vector<std::int64_t> position = std::vector<std::int64_t>(3);
  std::vector<std::uint64_t> admitted; // times of Accepted / Replaced
  std::map<std::uint16_t, std::uint64_t> rejects;

  void check(const ouch::Response &r, std::uint64_t now) {
    switch (r.type) {
    case 'A':
    case 'U': {
      ASSERT_LE(r.type == 'A' ? r.quantity : 0u, l.maxOrderQty);
      const std::uint64_t ref = kRef;
      const std::uint64_t diff = r.price > ref ? r.price - ref : ref - r.price;
      ASSERT_LE(diff * 10'000, std::uint64_t{l.collarBps} * ref);
      if (r.type == 'A') {
        ASSERT_LE(static_cast<std::int64_t>(r.price) * r.quantity, l.maxNotional);
        std::uint16_t s = 0;
        while (symbols[s] != r.symbol)
          ++s;
        orders[r.userRef] = {s, r.side == 'B' ? Side::Buy : Side::Sell};
      } else {
        auto it = orders.find(r.origUserRef);
        ASSERT_NE(it, orders.end());
        orders[r.userRef] = it->second;
      }
      admitted.push_back(now);
      break;
    }
    case 'E': {
      auto it = orders.find(r.userRef);
      ASSERT_NE(it, orders.end());
      const std::int64_t q = r.quantity;
      position[it->second.symbol] += it->second.side == Side::Buy ? q : -q;
      std::int64_t total = 0;
      for (std::int64_t p : position) {
        ASSERT_LE(std::abs(p), l.maxSymbolPosition);
        total += std::abs(p);
      }
      ASSERT_LE(total, l.maxTotalPosition);
      break;
    }
    case 'J':
      ++rejects[r.rejectCode];
      break;
    default:
      break;
    }
  }

  // In any window, admissions cannot exceed the burst plus the refill.
  void checkRate() const {
    for (std::size_t i = 0; i < admitted.size(); ++i) {
      // The window of admissions starting at i, sized burst + 1: its span
      // must be long enough to have refilled at least one token.
      const std::size_t j = i + l.burst;
      if (j >= admitted.size())
        break;
      const std::uint64_t span = admitted[j] - admitted[i];
      const std::uint64_t allowed =
          l.burst + span * l.ratePerSec / kSec; // tokens available in span
      ASSERT_LE(j - i + 1, allowed) << "admission " << i;
    }
  }
};
} // namespace

TEST(RiskProperty, NoAcceptedOrderEverBreachesALimit) {
  std::size_t steps = 2'000'000;
  if (const char *env = std::getenv("GW_PROPERTY_STEPS"))
    steps = std::strtoull(env, nullptr, 10);
  RiskLimits l = testLimits();
  l.maxNotional = 80'000LL * 10'000; // some large orders fail it
  l.ratePerSec = 500;
  l.burst = 5;
  std::vector<SymbolConfig> syms{{"AAA", kRef}, {"BBB", kRef}, {"CCC", kRef}};
  std::vector<Account::Config> cfgs(2);
  for (auto &c : cfgs) {
    c.limits = l;
    c.maxOrders = 4'096;
    c.journalSlots = 1u << 12;
  }
  Inline ex(syms, cfgs, 1u << 14);
  std::mt19937_64 rng(12345);
  std::vector<Observer> obs{{l, syms}, {l, syms}};
  std::vector<std::uint32_t> nextRef{1, 1};
  std::vector<std::vector<std::uint32_t>> refs(2); // refs sent, for cancels
  const char *names[] = {"AAA", "BBB", "CCC"};

  for (std::size_t step = 0; step < steps; ++step) {
    // Bursts of same-time messages hit the rate limit; gaps refill it.
    if (rng() % 4 == 0)
      ex.now += rng() % 200'000;
    const std::uint16_t a = rng() % 2;
    const unsigned kind = rng() % 10;
    std::vector<std::uint32_t> &mine = refs[a];
    // Cancels and replaces aim at recent orders, which are the live ones;
    // without them resting orders pile up and hold every limit at its cap.
    auto recent = [&] {
      const std::size_t k = std::min<std::size_t>(mine.size(), 64);
      return mine[mine.size() - 1 - rng() % k];
    };
    if (rng() % 2'000 == 0) {
      // Kill switch on and off again: every resting order is cancelled,
      // which keeps old orders from holding the limits forever.
      ex.toggle(a, 'D', nextRef[a]++);
      ASSERT_EQ(ex.accounts[a]->liveOrders(), 0u) << "step " << step;
      for (std::uint16_t s = 0; s < 3; ++s) {
        const Exposure &e = ex.accounts[a]->risk().exposure(s);
        ASSERT_EQ(e.openBuy, 0) << "step " << step;
        ASSERT_EQ(e.openSell, 0) << "step " << step;
      }
      ex.toggle(a, 'E', nextRef[a]++);
    } else if (kind < 5 || mine.empty()) {
      // New order: sizes and prices straddle every limit.
      const std::uint32_t qty = 1 + rng() % 1'100;
      const std::int64_t off = static_cast<std::int64_t>(rng() % 11'0000) - 5'5000;
      const std::uint64_t price = static_cast<std::uint64_t>(kRef + off);
      const char side = rng() % 2 ? 'B' : 'S';
      const std::uint32_t ref = nextRef[a]++;
      ex.enter(a, ref, side, qty, names[rng() % 3], price,
               rng() % 5 == 0 ? ouch::tif::Ioc : ouch::tif::Day);
      mine.push_back(ref);
    } else if (kind < 8) {
      const std::uint32_t ref = recent();
      ex.cancel(a, ref, rng() % 3 == 0 ? static_cast<std::uint32_t>(rng() % 800) : 0);
    } else {
      const std::uint32_t orig = recent();
      const std::uint32_t ref = nextRef[a]++;
      const std::int64_t off = static_cast<std::int64_t>(rng() % 12'0000) - 6'0000;
      ex.replace(a, orig, ref, 1 + rng() % 1'200,
                 static_cast<std::uint64_t>(kRef + off));
      mine.push_back(ref);
    }
    if (mine.size() > 2'000)
      mine.erase(mine.begin(), mine.begin() + 1'000);
    for (std::uint16_t k = 0; k < 2; ++k)
      for (const ouch::Response &r : ex.responses(k)) {
        obs[k].check(r, ex.now);
        if (::testing::Test::HasFatalFailure())
          FAIL() << "step " << step << " account " << k;
      }
  }
  std::uint64_t fills = 0;
  for (int a = 0; a < 2; ++a) {
    obs[a].checkRate();
    fills += ex.accounts[a]->stats().executed;
    // The run must have exercised every check, or it proves little.
    for (Reject why : {Reject::OrderSize, Reject::OrderNotional,
                       Reject::FatFinger, Reject::SymbolPosition,
                       Reject::TotalPosition, Reject::RateLimit})
      EXPECT_GT(obs[a].rejects[static_cast<std::uint16_t>(why)], 0u)
          << rejectName(static_cast<std::uint16_t>(why));
    EXPECT_GT(obs[a].admitted.size(), steps / 100);
  }
  EXPECT_GT(fills, steps / 100);
}
