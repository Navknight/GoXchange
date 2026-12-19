#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch_synth.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <string>
#include <vector>

using namespace itch;

namespace {
using Bytes = std::vector<std::uint8_t>;

// Builds a message from hand-written byte groups and prefixes the 2-byte
// big-endian length, exactly as it appears in a NASDAQ file.
Bytes frame(std::initializer_list<Bytes> parts) {
  Bytes body;
  for (const Bytes &p : parts)
    body.insert(body.end(), p.begin(), p.end());
  Bytes out{static_cast<std::uint8_t>(body.size() >> 8),
            static_cast<std::uint8_t>(body.size() & 0xff)};
  out.insert(out.end(), body.begin(), body.end());
  return out;
}
Bytes str(const std::string &s) { return Bytes(s.begin(), s.end()); }
Bytes cat(std::initializer_list<Bytes> parts) {
  Bytes out;
  for (const Bytes &p : parts)
    out.insert(out.end(), p.begin(), p.end());
  return out;
}

// Header bytes shared by the tests: locate 0x1234, tracking 7, timestamp
// 0x000102030405 ns.
const Bytes kLocTrackTs{0x12, 0x34, 0x00, 0x07, 0x00,
                        0x01, 0x02, 0x03, 0x04, 0x05};
const Bytes kRef{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
constexpr std::uint64_t kRefValue = 0x0102030405060708ull;

struct Capture {
  Bytes data; // decoded messages point into this (zero-copy), so keep it
  std::vector<SystemEvent> sys;
  std::vector<StockDirectory> dir;
  std::vector<AddOrder> add;
  std::vector<OrderExecuted> exec;
  std::vector<OrderExecutedWithPrice> execPx;
  std::vector<OrderCancel> cancel;
  std::vector<OrderDelete> del;
  std::vector<OrderReplace> replace;
  std::vector<Trade> trade;
  std::vector<char> other;
  void onSystemEvent(const SystemEvent &m) { sys.push_back(m); }
  void onStockDirectory(const StockDirectory &m) { dir.push_back(m); }
  void onAddOrder(const AddOrder &m) { add.push_back(m); }
  void onOrderExecuted(const OrderExecuted &m) { exec.push_back(m); }
  void onOrderExecutedWithPrice(const OrderExecutedWithPrice &m) {
    execPx.push_back(m);
  }
  void onOrderCancel(const OrderCancel &m) { cancel.push_back(m); }
  void onOrderDelete(const OrderDelete &m) { del.push_back(m); }
  void onOrderReplace(const OrderReplace &m) { replace.push_back(m); }
  void onTrade(const Trade &m) { trade.push_back(m); }
  void onOther(char t, const std::uint8_t *, std::size_t) {
    other.push_back(t);
  }
};

Capture parseAll(const Bytes &b, Error expect = Error::None) {
  Capture c;
  c.data = b;
  Reader r(c.data.data(), c.data.size());
  r.run(c);
  EXPECT_EQ(r.error(), expect) << describe(r.error());
  return c;
}

void expectHeader(const Header &h, char type) {
  EXPECT_EQ(h.type, type);
  EXPECT_EQ(h.locate, 0x1234);
  EXPECT_EQ(h.tracking, 7);
  EXPECT_EQ(h.timestamp, 0x000102030405ull);
}
}

TEST(ItchFields, BigEndianReaders) {
  const std::uint8_t b[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
  EXPECT_EQ(be16(b), 0x0102);
  EXPECT_EQ(be32(b), 0x01020304u);
  EXPECT_EQ(be48(b), 0x010203040506ull);
  EXPECT_EQ(be64(b), 0x0102030405060708ull);
  const std::uint8_t ff[8] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  EXPECT_EQ(be16(ff), 0xffffu);
  EXPECT_EQ(be32(ff), 0xffffffffu);
  EXPECT_EQ(be48(ff), (1ull << 48) - 1);
  EXPECT_EQ(be64(ff), ~0ull);
}

TEST(ItchParse, SystemEvent) {
  const Capture c = parseAll(frame({str("S"), kLocTrackTs, str("Q")}));
  ASSERT_EQ(c.sys.size(), 1u);
  expectHeader(c.sys[0].h, 'S');
  EXPECT_EQ(c.sys[0].event, 'Q');
}

TEST(ItchParse, StockDirectory) {
  const Capture c = parseAll(frame({str("R"),
                                    kLocTrackTs,
                                    str("AAPL    "),
                                    str("Q"),
                                    str("N"),
                                    {0x00, 0x00, 0x00, 0x64}, // round lot 100
                                    str("N"),
                                    str("C"),
                                    str("  "),
                                    str("P"),
                                    str("N"),
                                    str("N"),
                                    str("1"),
                                    str("N"),
                                    {0x00, 0x00, 0x00, 0x00},
                                    str("N")}));
  ASSERT_EQ(c.dir.size(), 1u);
  expectHeader(c.dir[0].h, 'R');
  EXPECT_EQ(std::string(c.dir[0].stock, 8), "AAPL    ");
  EXPECT_EQ(c.dir[0].marketCategory, 'Q');
  EXPECT_EQ(c.dir[0].financialStatus, 'N');
  EXPECT_EQ(c.dir[0].roundLotSize, 100u);
}

TEST(ItchParse, AddOrder) {
  // $175.0000 = 1750000 = 0x001AB3F0
  const Capture c = parseAll(frame({str("A"),
                                    kLocTrackTs,
                                    kRef,
                                    str("B"),
                                    {0x00, 0x00, 0x01, 0x2C},
                                    str("AAPL    "),
                                    {0x00, 0x1A, 0xB3, 0xF0}}));
  ASSERT_EQ(c.add.size(), 1u);
  const AddOrder &a = c.add[0];
  expectHeader(a.h, 'A');
  EXPECT_EQ(a.ref, kRefValue);
  EXPECT_EQ(a.side, 'B');
  EXPECT_EQ(a.shares, 300u);
  EXPECT_EQ(std::string(a.stock, 8), "AAPL    ");
  EXPECT_EQ(a.price, 1750000u);
  EXPECT_EQ(a.mpid, nullptr);
}

TEST(ItchParse, AddOrderMpidBoundaryValues) {
  const Bytes ff4{0xff, 0xff, 0xff, 0xff};
  const Bytes ff8 = cat({ff4, ff4});
  const Capture c = parseAll(
      frame({str("F"),
             {0xff, 0xff, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
             ff8,
             str("S"),
             ff4,
             str("ZVZZT   "),
             ff4,
             str("GSCO")}));
  ASSERT_EQ(c.add.size(), 1u);
  const AddOrder &a = c.add[0];
  EXPECT_EQ(a.h.type, 'F');
  EXPECT_EQ(a.h.locate, 0xffff);
  EXPECT_EQ(a.h.tracking, 0);
  EXPECT_EQ(a.h.timestamp, (1ull << 48) - 1);
  EXPECT_EQ(a.ref, ~0ull);
  EXPECT_EQ(a.side, 'S');
  EXPECT_EQ(a.shares, 0xffffffffu);
  EXPECT_EQ(a.price, 0xffffffffu);
  ASSERT_NE(a.mpid, nullptr);
  EXPECT_EQ(std::string(a.mpid, 4), "GSCO");
}

TEST(ItchParse, OrderExecuted) {
  const Capture c = parseAll(frame({str("E"),
                                    kLocTrackTs,
                                    kRef,
                                    {0x00, 0x00, 0x00, 0x64},
                                    {0, 0, 0, 0, 0, 0, 0x30, 0x39}}));
  ASSERT_EQ(c.exec.size(), 1u);
  expectHeader(c.exec[0].h, 'E');
  EXPECT_EQ(c.exec[0].ref, kRefValue);
  EXPECT_EQ(c.exec[0].shares, 100u);
  EXPECT_EQ(c.exec[0].match, 12345u);
}

TEST(ItchParse, OrderExecutedWithPrice) {
  const Capture c = parseAll(frame({str("C"),
                                    kLocTrackTs,
                                    kRef,
                                    {0x00, 0x00, 0x00, 0x01},
                                    {0x80, 0, 0, 0, 0, 0, 0, 0x01},
                                    str("N"),
                                    {0x00, 0x0F, 0x42, 0x40}}));
  ASSERT_EQ(c.execPx.size(), 1u);
  expectHeader(c.execPx[0].h, 'C');
  EXPECT_EQ(c.execPx[0].shares, 1u);
  EXPECT_EQ(c.execPx[0].match, 0x8000000000000001ull);
  EXPECT_EQ(c.execPx[0].printable, 'N');
  EXPECT_EQ(c.execPx[0].price, 1000000u); // $100.0000
}

TEST(ItchParse, OrderCancelAndDelete) {
  const Bytes b = cat({frame({str("X"), kLocTrackTs, kRef, {0, 0, 0x01, 0}}),
                       frame({str("D"), kLocTrackTs, kRef})});
  const Capture c = parseAll(b);
  ASSERT_EQ(c.cancel.size(), 1u);
  expectHeader(c.cancel[0].h, 'X');
  EXPECT_EQ(c.cancel[0].ref, kRefValue);
  EXPECT_EQ(c.cancel[0].shares, 256u);
  ASSERT_EQ(c.del.size(), 1u);
  expectHeader(c.del[0].h, 'D');
  EXPECT_EQ(c.del[0].ref, kRefValue);
}

TEST(ItchParse, OrderReplace) {
  const Capture c = parseAll(frame({str("U"),
                                    kLocTrackTs,
                                    kRef,
                                    {0, 0, 0, 0, 0, 0, 0, 0x09},
                                    {0x00, 0x00, 0x00, 0xC8},
                                    {0x00, 0x00, 0x27, 0x10}}));
  ASSERT_EQ(c.replace.size(), 1u);
  expectHeader(c.replace[0].h, 'U');
  EXPECT_EQ(c.replace[0].oldRef, kRefValue);
  EXPECT_EQ(c.replace[0].newRef, 9u);
  EXPECT_EQ(c.replace[0].shares, 200u);
  EXPECT_EQ(c.replace[0].price, 10000u); // $1.0000
}

TEST(ItchParse, Trade) {
  const Capture c = parseAll(frame({str("P"),
                                    kLocTrackTs,
                                    {0, 0, 0, 0, 0, 0, 0, 0},
                                    str("S"),
                                    {0x00, 0x00, 0x00, 0x32},
                                    str("MSFT    "),
                                    {0x00, 0x00, 0x00, 0x01},
                                    {0, 0, 0, 0, 0, 0, 0x01, 0x00}}));
  ASSERT_EQ(c.trade.size(), 1u);
  expectHeader(c.trade[0].h, 'P');
  EXPECT_EQ(c.trade[0].ref, 0u);
  EXPECT_EQ(c.trade[0].side, 'S');
  EXPECT_EQ(c.trade[0].shares, 50u);
  EXPECT_EQ(std::string(c.trade[0].stock, 8), "MSFT    ");
  EXPECT_EQ(c.trade[0].price, 1u); // $0.0001, the smallest price
  EXPECT_EQ(c.trade[0].match, 256u);
}

TEST(ItchParse, UnknownTypesAreSkippedByLength) {
  // 'H' trading action (25 bytes) and a made-up type '~' of 3 bytes sit
  // between two known messages; both known ones must still decode.
  const Bytes b = cat({frame({str("S"), kLocTrackTs, str("O")}),
                       frame({str("H"), kLocTrackTs, str("AAPL    "), str("T"),
                              str(" "), str("    ")}),
                       frame({str("~"), {0xAA, 0xBB}}),
                       frame({str("D"), kLocTrackTs, kRef})});
  const Capture c = parseAll(b);
  EXPECT_EQ(c.sys.size(), 1u);
  EXPECT_EQ(c.other, (std::vector<char>{'H', '~'}));
  ASSERT_EQ(c.del.size(), 1u);
  EXPECT_EQ(c.del[0].ref, kRefValue);
}

TEST(ItchErrors, KnownTypeWithWrongLength) {
  // An Add with one byte missing: framing is intact but the type's fixed
  // size is not, so the stream is not ITCH 5.0 (or is corrupt).
  Bytes b = frame({str("A"),
                   kLocTrackTs,
                   kRef,
                   str("B"),
                   {0, 0, 0, 1},
                   str("AAPL    "),
                   {0, 0, 1}});
  Reader r(b.data(), b.size());
  Capture c;
  EXPECT_EQ(r.run(c), 0u);
  EXPECT_EQ(r.error(), Error::BadLength);
  EXPECT_EQ(r.offset(), 0u);
  EXPECT_TRUE(c.add.empty());
}

TEST(ItchErrors, ZeroLength) {
  const Bytes b = cat({frame({str("D"), kLocTrackTs, kRef}), Bytes{0, 0}});
  Reader r(b.data(), b.size());
  Capture c;
  EXPECT_EQ(r.run(c), 1u);
  EXPECT_EQ(r.error(), Error::EmptyMessage);
  EXPECT_EQ(r.offset(), 21u);
}

TEST(ItchErrors, TruncatedLengthAndMessage) {
  const Bytes good = frame({str("D"), kLocTrackTs, kRef});
  {
    Bytes b = cat({good, Bytes{0x00}});
    Reader r(b.data(), b.size());
    Capture c;
    EXPECT_EQ(r.run(c), 1u);
    EXPECT_EQ(r.error(), Error::TruncatedLength);
  }
  {
    Bytes b = cat({good, good});
    b.pop_back();
    Reader r(b.data(), b.size());
    Capture c;
    EXPECT_EQ(r.run(c), 1u);
    EXPECT_EQ(r.error(), Error::TruncatedMessage);
    EXPECT_EQ(r.offset(), good.size());
  }
  {
    Reader r(good.data(), 0); // empty input is a clean end
    Capture c;
    EXPECT_EQ(r.run(c), 0u);
    EXPECT_EQ(r.error(), Error::None);
  }
}

// Cutting a valid stream anywhere must stop cleanly: an error unless the cut
// falls exactly on a frame boundary, never a read past the end (ASan checks
// this: each cut is copied into an exact-size heap buffer).
TEST(ItchErrors, EveryTruncationPointIsHandled) {
  const synth::Stream st = synth::generate({.symbols = 5, .messages = 300});
  std::vector<std::size_t> boundaries{0};
  {
    Reader r(st.bytes.data(), st.bytes.size());
    Capture c;
    while (r.next(c))
      boundaries.push_back(r.offset());
    ASSERT_EQ(r.error(), Error::None);
  }
  std::size_t b = 0;
  for (std::size_t cut = 0; cut <= st.bytes.size(); ++cut) {
    while (b + 1 < boundaries.size() && boundaries[b + 1] <= cut)
      ++b;
    const Bytes part(st.bytes.begin(),
                     st.bytes.begin() + static_cast<long>(cut));
    Capture c;
    Reader r(part.data(), part.size());
    r.run(c);
    ASSERT_EQ(r.count(), b) << "cut " << cut;
    if (boundaries[b] == cut)
      ASSERT_EQ(r.error(), Error::None) << "cut " << cut;
    else
      ASSERT_NE(r.error(), Error::None) << "cut " << cut;
  }
}

// Random bytes, and a valid stream with random bytes flipped, through the
// full builder: whatever the decoder makes of it, nothing may crash or read
// out of bounds, and the books must stay internally consistent.
TEST(ItchErrors, CorruptInputDoesNotCrash) {
  synth::Rng rng(7);
  for (int round = 0; round < 300; ++round) {
    Bytes b(1 + rng.below(600));
    for (auto &x : b)
      x = static_cast<std::uint8_t>(rng.next());
    if (round % 2)
      b[0] = 0; // small lengths, more frames
    BookBuilder builder(Plan::uniform(64, 16, 64));
    Reader r(b.data(), b.size());
    r.run(builder);
  }
  const synth::Stream st = synth::generate({.symbols = 8, .messages = 3000});
  for (int round = 0; round < 50; ++round) {
    Bytes b = st.bytes;
    for (int k = 0; k < 20; ++k)
      b[rng.below(static_cast<std::uint32_t>(b.size()))] ^=
          static_cast<std::uint8_t>(1 + rng.below(255));
    BookBuilder builder(Plan::uniform(8, 8192, 8192));
    Reader r(b.data(), b.size());
    r.run(builder);
    std::size_t live = 0;
    for (std::uint16_t loc = 1; loc <= 8; ++loc) {
      const auto *book = builder.bookFor(loc);
      std::vector<lob::LevelView> bids, asks;
      book->snapshot(1u << 20, bids, asks);
      std::size_t orders = 0;
      for (const auto *side : {&bids, &asks})
        for (const auto &l : *side) {
          orders += l.orders;
          EXPECT_GT(l.quantity, 0);
        }
      EXPECT_EQ(orders, book->orderCount());
      live += orders;
    }
    EXPECT_EQ(live, builder.liveOrders());
  }
}
