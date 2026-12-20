#include "bt/backtest.hpp"
#include "bt/fill_model.hpp"
#include "bt/strategies.hpp"
#include "itch_synth.hpp"

#include <gtest/gtest.h>

#include <vector>

using namespace bt;

namespace {

// ---- fill model on its own ------------------------------------------------

std::vector<Fill> fills;

// Market orders: stamp() hands out sequence numbers 1, 2, 3, ...
TEST(FillModel, QueuePositionFollowsOrdersAhead) {
  FillModel fm;
  const auto a = fm.stamp(), b = fm.stamp(), c = fm.stamp(); // 100,200,300
  fm.submit(7, Side::Buy, 10000, 100);
  ASSERT_EQ(fm.arrive(7, 10000, 10100, 600), Arrival::Accepted);
  EXPECT_EQ(fm.find(7)->ahead, 600);
  const auto behind = fm.stamp();

  fills.clear();
  fm.onReduce(Side::Buy, 10000, behind, 100, false, 1, fills);
  EXPECT_EQ(fm.find(7)->ahead, 600) << "a cancel behind us does not help";
  fm.onReduce(Side::Buy, 10000, b, 200, false, 2, fills);
  EXPECT_EQ(fm.find(7)->ahead, 400) << "a cancel ahead moves us up";
  fm.onReduce(Side::Buy, 10000, a, 100, true, 3, fills);
  EXPECT_EQ(fm.find(7)->ahead, 300) << "an execution ahead moves us up";
  fm.onReduce(Side::Buy, 10000, behind, 50, true, 4, fills);
  EXPECT_TRUE(fills.empty()) << "orders still ahead: no fill";
  EXPECT_EQ(fm.fifoViolations(), 1u);
  fm.onReduce(Side::Buy, 10000, c, 300, false, 5, fills);
  EXPECT_EQ(fm.find(7)->ahead, 0);

  fm.onReduce(Side::Buy, 10000, behind, 60, true, 6, fills);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0], (Fill{6, 7, Side::Buy, 10000, 60}));
  EXPECT_EQ(fm.find(7)->remaining, 40);
  fm.onReduce(Side::Buy, 10000, behind, 90, true, 7, fills);
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[1].qty, 40) << "never more than we have left";
  EXPECT_EQ(fm.find(7), nullptr) << "filled orders are removed";
}

TEST(FillModel, TradeThroughFillsWholeLevel) {
  FillModel fm;
  const auto worse = fm.stamp();
  fm.submit(1, Side::Buy, 10000, 100);
  fm.submit(2, Side::Sell, 10200, 100);
  ASSERT_EQ(fm.arrive(1, 9900, 10300, 500), Arrival::Accepted);
  ASSERT_EQ(fm.arrive(2, 9900, 10300, 0), Arrival::Accepted);
  fills.clear();
  fm.onReduce(Side::Buy, 9900, worse, 30, true, 1, fills); // bid below ours
  fm.onReduce(Side::Sell, 10300, worse, 500, true, 2, fills); // ask above
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0], (Fill{1, 1, Side::Buy, 10000, 30}));
  EXPECT_EQ(fills[1], (Fill{2, 2, Side::Sell, 10200, 100}));
  // A better-priced execution on our side says nothing about our level.
  fm.onReduce(Side::Buy, 10100, worse, 30, true, 3, fills);
  EXPECT_EQ(fills.size(), 2u);
}

TEST(FillModel, PostOnlyAndInFlightOrders) {
  FillModel fm;
  fm.submit(1, Side::Buy, 10100, 100);
  EXPECT_EQ(fm.arrive(1, 10000, 10100, 0), Arrival::WouldCross);
  EXPECT_EQ(fm.find(1), nullptr);
  fm.submit(2, Side::Sell, 10000, 100);
  EXPECT_EQ(fm.arrive(2, 10000, 10100, 0), Arrival::WouldCross);

  fm.submit(3, Side::Buy, 10000, 100); // in flight, not live
  const auto behind = fm.stamp();
  fills.clear();
  fm.onReduce(Side::Buy, 9900, behind, 100, true, 1, fills);
  EXPECT_TRUE(fills.empty()) << "an order still in flight cannot fill";
  fm.cancelArrived(3);
  EXPECT_EQ(fm.arrive(3, 10000, 10100, 0), Arrival::Unknown);
}

// ---- strategies -----------------------------------------------------------

TEST(Strategies, MarketMakerSkewsWithInventory) {
  MarketMaker mm;
  const View flat{0, 10000, 10100, 500, 500, 0};
  Quotes q = mm.onMarket(flat);
  EXPECT_EQ(q.bid, 10000);
  EXPECT_EQ(q.ask, 10100);
  View longer = flat;
  longer.position = 200; // r = mid - 1 tick
  q = mm.onMarket(longer);
  EXPECT_EQ(q.bid, 9900);
  EXPECT_EQ(q.ask, 10100) << "the ask is clamped to stay passive";
  longer.position = 500;
  EXPECT_EQ(mm.onMarket(longer).bidQty, 0) << "at the limit: no more buying";
}

TEST(Strategies, ImbalanceJoinsTheHeavySide) {
  Imbalance s;
  Quotes q = s.onMarket({0, 10000, 10100, 900, 100, 0}); // imb = 0.8
  EXPECT_EQ(q.bidQty, 100);
  EXPECT_EQ(q.askQty, 0);
  q = s.onMarket({0, 10000, 10100, 100, 900, 0});
  EXPECT_EQ(q.bidQty, 0);
  EXPECT_EQ(q.askQty, 100);
  q = s.onMarket({0, 10000, 10100, 500, 500, 200}); // long, neutral book
  EXPECT_EQ(q.bidQty, 0);
  EXPECT_EQ(q.askQty, 100) << "work off inventory";
}

// ---- backtest on hand-built ITCH messages ---------------------------------

constexpr std::uint16_t kLoc = 1;

struct Feed {
  std::vector<std::uint8_t> bytes;
  itch::synth::Writer w{bytes};
  void add(Ts ts, std::uint64_t ref, char side, std::uint32_t qty,
           std::uint32_t px) {
    w.begin(36, 'A', kLoc, ts);
    w.u64(ref), w.u8(static_cast<std::uint8_t>(side)), w.u32(qty);
    w.chars("TEST", 8), w.u32(px);
  }
  void exec(Ts ts, std::uint64_t ref, std::uint32_t qty) {
    w.begin(31, 'E', kLoc, ts);
    w.u64(ref), w.u32(qty), w.u64(ts);
  }
  void del(Ts ts, std::uint64_t ref) {
    w.begin(19, 'D', kLoc, ts);
    w.u64(ref);
  }
};

// Quotes one bid at a fixed price between `from` and `until`.
struct FixedBid final : Strategy {
  Price px;
  Ts from, until;
  FixedBid(Price p, Ts f, Ts u) : px(p), from(f), until(u) {}
  Quotes onMarket(const View &v) override {
    if (v.ts >= from && v.ts < until)
      return {px, 100, 0, 0};
    return {};
  }
};

Results runFeed(const Feed &f, Strategy &s, Ts latency) {
  Config cfg;
  cfg.locate = kLoc;
  cfg.latencyNs = latency;
  cfg.markouts = {500};
  Backtest bt(itch::Plan::uniform(1, 64, 64), s, cfg);
  itch::Reader r(f.bytes.data(), f.bytes.size());
  r.run(bt);
  EXPECT_EQ(r.error(), itch::Error::None);
  return bt.results();
}

// Decision at t=1000 to bid 10000. The arrival time decides who is ahead.
Feed latencyFeed() {
  Feed f;
  f.add(100, 1, 'S', 100, 10100);
  f.add(200, 2, 'B', 100, 10000);
  f.add(1000, 9, 'S', 100, 10200); // strategy starts quoting here
  f.exec(1500, 2, 100);            // the only order ahead trades away
  f.add(1600, 3, 'B', 100, 10000);
  f.add(2500, 4, 'B', 100, 10000);
  f.exec(3000, 3, 100);
  f.exec(3100, 4, 50);
  return f;
}

TEST(Backtest, LatencyDecidesQueuePosition) {
  {
    // Arrives at 2000: behind ref 3 (added 1600), ahead of ref 4 (2500).
    // Ref 3 trades at 3000, then ref 4 trades at 3100: that reaches us.
    FixedBid s(10000, 1000, ~Ts{0});
    const Results r = runFeed(latencyFeed(), s, 1000);
    ASSERT_EQ(r.fills.size(), 1u);
    EXPECT_EQ(r.fills[0], (Fill{3100, 1, Side::Buy, 10000, 50}));
    EXPECT_EQ(r.position, 50);
    EXPECT_EQ(r.cash, -50 * 10000);
  }
  {
    // Arrives at 3000 (delivered before the 3100 message): ref 4 is
    // ahead, so its execution only moves us up.
    FixedBid s(10000, 1000, ~Ts{0});
    const Results r = runFeed(latencyFeed(), s, 2000);
    EXPECT_TRUE(r.fills.empty());
    EXPECT_EQ(r.ordersAccepted, 1u);
  }
}

// The book empties at the end of the day; the position is marked at the
// last two-sided book, not at zero.
TEST(Backtest, FinalPositionIsMarkedAtLastTwoSidedBook) {
  Feed f = latencyFeed(); // ends long 50 at 10000; bid 10000, ask 10100
  f.del(4000, 1);          // ask now 10200 (ref 9): last two-sided book
  f.del(4100, 9);
  f.del(4200, 4);
  FixedBid s(10000, 1000, 3500);
  const Results r = runFeed(f, s, 1000);
  ASSERT_EQ(r.position, 50);
  EXPECT_EQ(r.lastBid, 10000);
  EXPECT_EQ(r.lastAsk, 10200);
  EXPECT_EQ(r.pnlAtMid(), 50 * (10100 - 10000));
  EXPECT_EQ(r.pnlAtTouch(), 0);
}

TEST(Backtest, CancelInFlightCanStillBeFilled) {
  Feed f;
  f.add(100, 1, 'S', 100, 10100);
  f.add(200, 2, 'B', 100, 9900);
  f.add(1000, 9, 'S', 100, 10200);  // decide: bid 10000 (empty level)
  f.add(3000, 3, 'B', 100, 10000);  // behind us
  f.add(5000, 10, 'S', 100, 10300); // decide: cancel, lands at 6000
  f.exec(5500, 3, 30);              // before the cancel lands: fill
  f.exec(6500, 3, 30);              // after: no fill
  FixedBid s(10000, 1000, 5000);
  const Results r = runFeed(f, s, 1000);
  ASSERT_EQ(r.fills.size(), 1u);
  EXPECT_EQ(r.fills[0], (Fill{5500, 1, Side::Buy, 10000, 30}));
  EXPECT_EQ(r.cancelsSent, 1u);
  // Mark-out at 500 ns: the mid at 6000 is (10000 + 10100) / 2 = 10050,
  // so a buy at 10000 is up 50 per share.
  EXPECT_EQ(r.markoutShares[1], 30);
  EXPECT_EQ(r.markoutSum[1] / 2, 50 * 30);
}

// ---- no lookahead ---------------------------------------------------------

// Wraps a strategy and keeps every View it was shown and every answer.
struct Recorder final : Strategy {
  Strategy &inner;
  struct Call {
    View v;
    Quotes q;
    bool operator==(const Call &o) const {
      return v.ts == o.v.ts && v.bid == o.v.bid && v.ask == o.v.ask &&
             v.bidQty == o.v.bidQty && v.askQty == o.v.askQty &&
             v.position == o.v.position && q.bid == o.q.bid &&
             q.bidQty == o.q.bidQty && q.ask == o.q.ask &&
             q.askQty == o.q.askQty;
    }
  };
  std::vector<Call> calls;
  explicit Recorder(Strategy &s) : inner(s) {}
  Quotes onMarket(const View &v) override {
    const Quotes q = inner.onMarket(v);
    calls.push_back({v, q});
    return q;
  }
};

const itch::synth::Stream &synthStream() {
  static const itch::synth::Stream st =
      itch::synth::generate({.symbols = 3, .messages = 200'000, .seed = 7});
  return st;
}

Config synthConfig() {
  Config c;
  c.locate = 1;
  c.latencyNs = 5'000;
  c.markouts = {100'000, 1'000'000};
  return c;
}

struct SynthRun {
  Results res;
  std::vector<Recorder::Call> calls;
};

SynthRun runSynth(Strategy &s, std::size_t limit = ~std::size_t{0}) {
  Recorder rec(s);
  Backtest bt(itch::Plan::uniform(3, 4096, 3 * 4096), rec, synthConfig());
  const auto &st = synthStream();
  itch::Reader r(st.bytes.data(), st.bytes.size());
  r.run(bt, limit);
  EXPECT_EQ(r.error(), itch::Error::None);
  EXPECT_EQ(bt.book().stats().unknownRef, 0u);
  EXPECT_EQ(bt.book().stats().rejected, 0u);
  return {bt.results(), rec.calls};
}

// If a strategy could see anything after its decision time, cutting the
// data short would change some decision made before the cut. SynthRun the same
// strategy on the full stream and on prefixes of it: every call made in a
// prefix run must match the full run call for call, and so must the fills.
// The views must also never go back in time.
TEST(NoLookahead, DecisionsDoNotDependOnLaterEvents) {
  MarketMaker mm;
  Imbalance obi;
  obi.threshold = 0.2;
  for (Strategy *s : {static_cast<Strategy *>(&mm),
                      static_cast<Strategy *>(&obi)}) {
    const SynthRun full = runSynth(*s);
    ASSERT_GT(full.calls.size(), 1000u);
    for (std::size_t i = 1; i < full.calls.size(); ++i)
      ASSERT_LE(full.calls[i - 1].v.ts, full.calls[i].v.ts);
    for (std::size_t cut : {20'000u, 77'777u, 150'000u}) {
      const SynthRun part = runSynth(*s, cut);
      ASSERT_LT(part.calls.size(), full.calls.size());
      for (std::size_t i = 0; i < part.calls.size(); ++i)
        ASSERT_TRUE(part.calls[i] == full.calls[i]) << "call " << i;
      ASSERT_LE(part.res.fills.size(), full.res.fills.size());
      for (std::size_t i = 0; i < part.res.fills.size(); ++i)
        ASSERT_EQ(part.res.fills[i], full.res.fills[i]) << "fill " << i;
    }
  }
}

// The strategy is handed the book as of each message, not a later one: an
// independent book builder fed the same prefix must show the same top.
TEST(NoLookahead, ViewMatchesTheBookAtThatMessage) {
  MarketMaker mm;
  const SynthRun full = runSynth(mm, 30'000);
  itch::BookBuilder ref(itch::Plan::uniform(3, 4096, 3 * 4096));
  const auto &st = synthStream();
  itch::Reader r(st.bytes.data(), st.bytes.size());
  std::size_t call = 0;
  // Locate-1 book messages are exactly the ones that call the strategy.
  struct Tap {
    itch::BookBuilder &b;
    std::uint16_t loc = 0;
    void onAddOrder(const itch::AddOrder &m) { b.onAddOrder(m), loc = m.h.locate; }
    void onOrderExecuted(const itch::OrderExecuted &m) { b.onOrderExecuted(m), loc = m.h.locate; }
    void onOrderExecutedWithPrice(const itch::OrderExecutedWithPrice &m) { b.onOrderExecutedWithPrice(m), loc = m.h.locate; }
    void onOrderCancel(const itch::OrderCancel &m) { b.onOrderCancel(m), loc = m.h.locate; }
    void onOrderDelete(const itch::OrderDelete &m) { b.onOrderDelete(m), loc = m.h.locate; }
    void onOrderReplace(const itch::OrderReplace &m) { b.onOrderReplace(m), loc = m.h.locate; }
  } tap{ref};
  while (r.count() < 30'000) {
    tap.loc = 0;
    ASSERT_TRUE(r.next(tap));
    if (tap.loc != 1)
      continue;
    ASSERT_LT(call, full.calls.size());
    const View &v = full.calls[call++].v;
    EXPECT_EQ(v.bid, ref.bbo(1).bid);
    EXPECT_EQ(v.ask, ref.bbo(1).ask);
  }
  EXPECT_EQ(call, full.calls.size());
}

// ---- end to end on the synthetic generator --------------------------------

TEST(Backtest, SyntheticRunIsDeterministicAndBalances) {
  MarketMaker mm;
  const SynthRun a = runSynth(mm);
  const SynthRun b = runSynth(mm);
  EXPECT_TRUE(a.res == b.res);
  const Results &r = a.res;
  ASSERT_GT(r.fills.size(), 10u);
  // Position and cash rebuild from the fills.
  Qty pos = 0, filled = 0;
  std::int64_t cash = 0;
  for (std::size_t i = 0; i < r.fills.size(); ++i) {
    const Fill &f = r.fills[i];
    const Qty q = f.side == Side::Buy ? f.qty : -f.qty;
    pos += q;
    cash -= q * f.price;
    filled += f.qty;
    EXPECT_EQ(r.positionAfterFill[i], pos);
  }
  EXPECT_EQ(pos, r.position);
  EXPECT_EQ(cash, r.cash);
  EXPECT_EQ(filled, r.sharesFilled);
  EXPECT_LE(r.sharesFilled, r.sharesAccepted);
  EXPECT_LE(r.ordersFilled, r.ordersAccepted);
  EXPECT_EQ(r.ordersAccepted + r.ordersRejected <= r.ordersSent, true);
  EXPECT_EQ(r.markoutShares[0], r.sharesFilled);
}

} // namespace
