#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch/pipeline.hpp"
#include "itch_synth.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <map>
#include <vector>

using namespace itch;

namespace {
// Independent naive reference: decodes the raw bytes itself (shifts, no
// shared code with itch::Reader) and keeps books as std::map price ->
// (total shares, order count). Deliberately simple and slow.
class NaiveReference {
public:
  struct Agg {
    std::int64_t qty = 0;
    std::uint32_t count = 0;
  };
  struct Book {
    std::map<std::uint32_t, Agg, std::greater<>> bids;
    std::map<std::uint32_t, Agg> asks;
  };
  struct Ord {
    std::uint16_t locate;
    char side;
    std::uint32_t price;
    std::uint32_t shares;
  };

  explicit NaiveReference(const std::vector<std::uint8_t> &b) {
    std::size_t i = 0;
    while (i + 2 <= b.size()) {
      const std::size_t n = std::size_t{b[i]} << 8 | b[i + 1];
      const std::uint8_t *m = &b[i + 2];
      apply(m);
      i += 2 + n;
    }
  }

  std::map<std::uint16_t, Book> books;
  std::map<std::uint64_t, Ord> orders;

private:
  static std::uint64_t get(const std::uint8_t *p, int bytes) {
    std::uint64_t v = 0;
    for (int k = 0; k < bytes; ++k)
      v = v << 8 | p[k];
    return v;
  }

  void put(std::uint64_t ref, const Ord &o) {
    orders[ref] = o;
    Agg &a = o.side == 'B' ? books[o.locate].bids[o.price]
                           : books[o.locate].asks[o.price];
    a.qty += o.shares;
    ++a.count;
  }
  void take(std::uint64_t ref, std::uint32_t shares) {
    auto it = orders.find(ref);
    if (it == orders.end())
      return;
    Ord &o = it->second;
    Book &bk = books[o.locate];
    auto adjust = [&](auto &side) {
      Agg &a = side[o.price];
      a.qty -= shares;
      if (shares == o.shares && --a.count == 0)
        side.erase(o.price);
    };
    if (o.side == 'B')
      adjust(bk.bids);
    else
      adjust(bk.asks);
    if ((o.shares -= shares) == 0)
      orders.erase(it);
  }

  void apply(const std::uint8_t *m) {
    const auto loc = static_cast<std::uint16_t>(get(m + 1, 2));
    switch (m[0]) {
    case 'A':
    case 'F':
      put(get(m + 11, 8), {loc, static_cast<char>(m[19]),
                           static_cast<std::uint32_t>(get(m + 32, 4)),
                           static_cast<std::uint32_t>(get(m + 20, 4))});
      break;
    case 'E':
    case 'C':
    case 'X':
      take(get(m + 11, 8), static_cast<std::uint32_t>(get(m + 19, 4)));
      break;
    case 'D': {
      const std::uint64_t ref = get(m + 11, 8);
      if (auto it = orders.find(ref); it != orders.end())
        take(ref, it->second.shares);
      break;
    }
    case 'U': {
      const std::uint64_t ref = get(m + 11, 8);
      auto it = orders.find(ref);
      if (it == orders.end())
        break;
      const char side = it->second.side;
      take(ref, it->second.shares);
      put(get(m + 19, 8),
          {loc, side, static_cast<std::uint32_t>(get(m + 31, 4)),
           static_cast<std::uint32_t>(get(m + 27, 4))});
      break;
    }
    default:
      break;
    }
  }
};

void expectSameBooks(BookBuilder &b, const NaiveReference &ref,
                     std::uint16_t symbols) {
  std::size_t total = 0;
  for (std::uint16_t loc = 1; loc <= symbols; ++loc) {
    const BookBuilder::Book *book = b.bookFor(loc);
    ASSERT_NE(book, nullptr) << "locate " << loc;
    std::vector<lob::LevelView> bids, asks;
    book->snapshot(1u << 20, bids, asks);
    total += book->orderCount();

    std::vector<lob::LevelView> wantBids, wantAsks;
    if (auto it = ref.books.find(loc); it != ref.books.end()) {
      for (const auto &[px, a] : it->second.bids)
        wantBids.push_back({px, a.qty, a.count});
      for (const auto &[px, a] : it->second.asks)
        wantAsks.push_back({px, a.qty, a.count});
    }
    ASSERT_EQ(bids, wantBids) << "bids, locate " << loc;
    ASSERT_EQ(asks, wantAsks) << "asks, locate " << loc;

    const Bbo bbo = b.bbo(loc);
    EXPECT_EQ(bbo.bid, wantBids.empty() ? 0 : wantBids.front().price);
    EXPECT_EQ(bbo.ask, wantAsks.empty() ? 0 : wantAsks.front().price);
    EXPECT_EQ(book->bestBid().value_or(0), bbo.bid);
    EXPECT_EQ(book->bestAsk().value_or(0), bbo.ask);
  }
  EXPECT_EQ(total, ref.orders.size());
  EXPECT_EQ(b.liveOrders(), ref.orders.size());
}

// A tiny scripted feed for the edge-case tests (locates 1 and 2).
struct Feed {
  std::vector<std::uint8_t> bytes;
  synth::Writer w{bytes};
  void add(std::uint16_t loc, std::uint64_t ref, char side, std::uint32_t qty,
           std::uint32_t px) {
    w.begin(36, 'A', loc, 0);
    w.u64(ref), w.u8(static_cast<std::uint8_t>(side)), w.u32(qty);
    w.chars("TEST", 8), w.u32(px);
  }
  void exec(std::uint16_t loc, std::uint64_t ref, std::uint32_t qty) {
    w.begin(31, 'E', loc, 0);
    w.u64(ref), w.u32(qty), w.u64(1);
  }
  void cancel(std::uint16_t loc, std::uint64_t ref, std::uint32_t qty) {
    w.begin(23, 'X', loc, 0);
    w.u64(ref), w.u32(qty);
  }
  void del(std::uint16_t loc, std::uint64_t ref) {
    w.begin(19, 'D', loc, 0);
    w.u64(ref);
  }
  void replace(std::uint16_t loc, std::uint64_t from, std::uint64_t to,
               std::uint32_t qty, std::uint32_t px) {
    w.begin(35, 'U', loc, 0);
    w.u64(from), w.u64(to), w.u32(qty), w.u32(px);
  }
  BookBuilder run(Plan plan = Plan::uniform(2, 64, 64)) {
    BookBuilder b(plan);
    Reader r(bytes.data(), bytes.size());
    r.run(b);
    EXPECT_EQ(r.error(), Error::None);
    bytes.clear();
    return b;
  }
  void runInto(BookBuilder &b) {
    Reader r(bytes.data(), bytes.size());
    r.run(b);
    EXPECT_EQ(r.error(), Error::None);
    bytes.clear();
  }
};

lob::LevelView level(const BookBuilder &b, std::uint16_t loc, lob::Side side,
                     std::size_t rank = 0) {
  std::vector<lob::LevelView> bids, asks;
  b.bookFor(loc)->snapshot(rank + 1, bids, asks);
  const auto &v = side == lob::Side::Buy ? bids : asks;
  return v.size() > rank ? v[rank] : lob::LevelView{};
}
}

// The main correctness test: random add/execute/cancel/delete/replace flow
// over many symbols, replayed through the production path (plan scan sizing
// + BookBuilder) and compared, book by book and level by level, with the
// naive reference and with the generator's own record of live orders.
TEST(ItchDifferential, SyntheticStreamMatchesReference) {
  for (std::uint64_t seed : {1u, 2u, 3u, 42u}) {
    SCOPED_TRACE(seed);
    const synth::Config cfg{.symbols = 40, .messages = 200'000, .seed = seed};
    const synth::Stream st = synth::generate(cfg);

    PlanScan scan;
    Reader pr(st.bytes.data(), st.bytes.size());
    pr.run(scan);
    ASSERT_EQ(pr.error(), Error::None);
    EXPECT_EQ(scan.peakTotal, st.peakLive);

    BookBuilder b(scan.plan());
    Reader r(st.bytes.data(), st.bytes.size());
    EXPECT_EQ(r.run(b), st.messages);
    ASSERT_EQ(r.error(), Error::None);

    const Stats &s = b.stats();
    EXPECT_EQ(s.byType, st.byType);
    EXPECT_EQ(s.unknownRef + s.duplicateRef + s.overfill + s.rejected +
                  s.untracked,
              0u);

    expectSameBooks(b, NaiveReference(st.bytes),
                    static_cast<std::uint16_t>(cfg.symbols));

    // Known final state from the generator: every order, with its shares.
    ASSERT_EQ(b.liveOrders(), st.live.size());
    for (const synth::LiveOrder &o : st.live) {
      const lob::Order *got = b.order(o.locate, o.ref);
      ASSERT_NE(got, nullptr) << "ref " << o.ref;
      EXPECT_EQ(got->remaining, lob::Qty{o.shares});
      EXPECT_EQ(got->price, lob::Price{o.price});
      EXPECT_EQ(got->side, o.side == 'B' ? lob::Side::Buy : lob::Side::Sell);
    }
  }
}

TEST(ItchBook, AddExecuteToZeroRemovesOrder) {
  Feed f;
  f.add(1, 10, 'B', 300, 1000000);
  f.add(1, 11, 'S', 100, 1010000);
  BookBuilder b = f.run();
  EXPECT_EQ(b.bbo(1), (Bbo{1000000, 1010000}));

  f.exec(1, 10, 100); // partial: stays at the same price, 200 left
  f.runInto(b);
  EXPECT_EQ(b.order(1, 10)->remaining, 200);
  EXPECT_EQ(level(b, 1, lob::Side::Buy), (lob::LevelView{1000000, 200, 1}));
  EXPECT_EQ(b.stats().executedShares, 100u);

  f.exec(1, 10, 200); // the rest: no Delete follows in ITCH, order is gone
  f.runInto(b);
  EXPECT_EQ(b.order(1, 10), nullptr);
  EXPECT_EQ(b.bbo(1), (Bbo{0, 1010000}));
  EXPECT_EQ(b.liveOrders(), 1u);
}

TEST(ItchBook, PartialAndFullCancel) {
  Feed f;
  f.add(1, 10, 'S', 500, 2000000);
  f.cancel(1, 10, 120);
  BookBuilder b = f.run();
  EXPECT_EQ(b.order(1, 10)->remaining, 380);
  EXPECT_EQ(level(b, 1, lob::Side::Sell).quantity, 380);
  f.cancel(1, 10, 380); // cancelling everything left removes it
  f.runInto(b);
  EXPECT_EQ(b.order(1, 10), nullptr);
  EXPECT_EQ(b.bookFor(1)->orderCount(), 0u);
}

TEST(ItchBook, PartialExecutionKeepsQueuePosition) {
  Feed f;
  f.add(1, 10, 'B', 300, 1000000);
  f.add(1, 11, 'B', 300, 1000000);
  f.exec(1, 10, 50);
  BookBuilder b = f.run();
  EXPECT_EQ(b.order(1, 10)->next, b.order(1, 11)); // still first in line
  EXPECT_EQ(level(b, 1, lob::Side::Buy), (lob::LevelView{1000000, 550, 2}));
}

TEST(ItchBook, ReplaceKeepsSideTakesNewFieldsAndLosesPriority) {
  Feed f;
  f.add(1, 10, 'S', 300, 1500000);
  f.add(1, 11, 'S', 100, 1500000);
  f.add(1, 12, 'S', 100, 1600000);
  // U has no side field: the new order inherits 'S' from ref 10.
  f.replace(1, 10, 20, 250, 1500000);
  BookBuilder b = f.run();
  EXPECT_EQ(b.order(1, 10), nullptr);
  const lob::Order *n = b.order(1, 20);
  ASSERT_NE(n, nullptr);
  EXPECT_EQ(n->side, lob::Side::Sell);
  EXPECT_EQ(n->remaining, 250);
  EXPECT_EQ(n->price, 1500000);
  // Same price, but a replace goes to the back of the queue.
  EXPECT_EQ(b.order(1, 11)->next, n);
  EXPECT_EQ(n->next, nullptr);
  EXPECT_EQ(level(b, 1, lob::Side::Sell), (lob::LevelView{1500000, 350, 2}));

  f.replace(1, 20, 21, 10, 1700000); // moves price: level 1.50 shrinks
  f.runInto(b);
  EXPECT_EQ(level(b, 1, lob::Side::Sell, 0), (lob::LevelView{1500000, 100, 1}));
  EXPECT_EQ(level(b, 1, lob::Side::Sell, 2), (lob::LevelView{1700000, 10, 1}));
  EXPECT_EQ(b.bbo(1).ask, 1500000);
}

TEST(ItchBook, UnknownReferencesAreCountedAndIgnored) {
  Feed f;
  f.add(1, 10, 'B', 100, 1000000);
  f.exec(1, 99, 10);
  f.cancel(1, 99, 10);
  f.del(1, 99);
  f.replace(1, 99, 100, 10, 1000000); // new ref must not appear
  f.del(2, 10); // ref 10 exists, but on locate 1: not this book's order
  BookBuilder b = f.run();
  EXPECT_EQ(b.stats().unknownRef, 5u);
  EXPECT_EQ(b.order(1, 100), nullptr);
  EXPECT_EQ(b.order(1, 10)->remaining, 100);
  EXPECT_EQ(b.liveOrders(), 1u);
}

TEST(ItchBook, DuplicateOverfillUntrackedAndFull) {
  Feed f;
  f.add(1, 10, 'B', 100, 1000000);
  f.add(1, 10, 'S', 100, 1100000); // duplicate live reference
  f.add(1, 11, 'B', 100, 0);       // zero price: book rejects
  f.add(1, 12, 'B', 100, 990000);
  f.replace(1, 12, 10, 50, 990000); // new ref collides with a live one
  f.add(1, 13, 'B', 100, 980000);
  f.exec(1, 13, 150);               // more than the 100 resting
  f.add(3, 30, 'B', 100, 1000000);  // locate 3 has no book in this plan
  BookBuilder b = f.run();
  const Stats &s = b.stats();
  EXPECT_EQ(s.duplicateRef, 2u);
  EXPECT_EQ(s.rejected, 1u);
  EXPECT_EQ(s.overfill, 1u);
  EXPECT_EQ(s.untracked, 1u);
  EXPECT_EQ(s.unknownRef, 0u);
  EXPECT_EQ(b.order(1, 12), nullptr); // replaced away despite the collision
  EXPECT_EQ(b.order(1, 13), nullptr); // overfilled order removed
  EXPECT_EQ(b.order(1, 10)->side, lob::Side::Buy); // the live ref 10 untouched
  EXPECT_EQ(b.liveOrders(), 1u);

  Feed g; // a book sized for one order rejects the second
  g.add(1, 1, 'B', 100, 1000000);
  g.add(1, 2, 'B', 100, 1000000);
  BookBuilder small = g.run(Plan::uniform(1, 1, 8));
  EXPECT_EQ(small.stats().rejected, 1u);
  EXPECT_EQ(small.liveOrders(), 1u);
}

// Regression: a U whose new reference was already live used to leave the
// original order resting. The spec says the original is removed regardless,
// and PlanScan already removed it, so the two disagreed.
TEST(ItchBook, ReplaceWithCollidingNewRefStillRemovesOriginal) {
  Feed f;
  f.add(1, 10, 'B', 100, 1000000);
  f.add(1, 12, 'B', 200, 990000);
  f.replace(1, 12, 10, 50, 995000);
  BookBuilder b = f.run();
  EXPECT_EQ(b.order(1, 12), nullptr);
  EXPECT_EQ(b.order(1, 10)->remaining, 100); // the existing ref 10 is kept
  EXPECT_EQ(b.stats().duplicateRef, 1u);
  EXPECT_EQ(b.bookFor(1)->orderCount(), 1u);
  EXPECT_EQ(b.bbo(1), (Bbo{1000000, 0}));
}

// Regression: executed shares used to count the requested shares, including
// executions of unknown references and the excess of an overfill.
TEST(ItchBook, ExecutedSharesCountsOnlySharesTakenOff) {
  Feed f;
  f.add(1, 10, 'B', 100, 1000000);
  f.exec(1, 99, 40);  // unknown reference
  f.exec(1, 10, 150); // overfill: only 100 rest
  BookBuilder b = f.run();
  EXPECT_EQ(b.stats().unknownRef, 1u);
  EXPECT_EQ(b.stats().overfill, 1u);
  EXPECT_EQ(b.stats().executedShares, 100u);
}

TEST(ItchPlan, PeakLiveOrdersAndTopSymbols) {
  Feed f;
  f.add(1, 1, 'B', 100, 1000000);
  f.add(1, 2, 'B', 100, 1000000);
  f.exec(1, 1, 100); // full execution frees a slot
  f.add(1, 3, 'B', 100, 1000000);
  f.replace(1, 3, 4, 100, 1000000);
  f.add(2, 5, 'S', 100, 1000000);
  PlanScan scan;
  Reader r(f.bytes.data(), f.bytes.size());
  r.run(scan);
  EXPECT_EQ(scan.peak[1], 2u);
  EXPECT_EQ(scan.peak[2], 1u);
  EXPECT_EQ(scan.peakTotal, 3u);
  const Plan all = scan.plan();
  EXPECT_EQ(all.capacity[1], 2u);
  EXPECT_EQ(all.capacity[2], 1u);
  EXPECT_EQ(all.maxLiveOrders, 3u);
  const Plan top = scan.plan(1); // locate 1 has more adds
  EXPECT_EQ(top.capacity[1], 2u);
  EXPECT_EQ(top.capacity[2], 0u);
  EXPECT_EQ(top.maxLiveOrders, 2u);
}

// The threaded replay must give exactly the single-threaded result. A tiny
// queue makes the reader hit the full path and the book thread the empty
// path all the time.
TEST(ItchPipeline, MatchesSingleThreadedReplay) {
  const synth::Config cfg{.symbols = 40, .messages = 200'000, .seed = 7};
  const synth::Stream st = synth::generate(cfg);
  PlanScan scan;
  Reader pr(st.bytes.data(), st.bytes.size());
  pr.run(scan);

  BookBuilder direct(scan.plan());
  Reader r(st.bytes.data(), st.bytes.size());
  r.run(direct);

  BookBuilder piped(scan.plan());
  const PipelineResult res =
      runPipeline<8>(st.bytes.data(), st.bytes.size(), piped, -1);
  EXPECT_EQ(res.messages, st.messages);
  EXPECT_EQ(res.error, Error::None);
  EXPECT_EQ(piped.stats(), direct.stats());
  EXPECT_EQ(piped.liveOrders(), direct.liveOrders());
  expectSameBooks(piped, NaiveReference(st.bytes),
                  static_cast<std::uint16_t>(cfg.symbols));

  // A truncated tail stops both paths at the same frame with the same error.
  BookBuilder cut(scan.plan());
  const PipelineResult bad =
      runPipeline<8>(st.bytes.data(), st.bytes.size() - 1, cut, -1);
  Reader rc(st.bytes.data(), st.bytes.size() - 1);
  BookBuilder cutDirect(scan.plan());
  EXPECT_EQ(bad.messages, rc.run(cutDirect));
  EXPECT_EQ(bad.error, rc.error());
  EXPECT_EQ(bad.offset, rc.offset());
  EXPECT_EQ(cut.stats(), cutDirect.stats());
}
