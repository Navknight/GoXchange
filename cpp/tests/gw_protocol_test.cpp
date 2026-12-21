// Byte-level tests for the SoupBinTCP framing and the OUCH 5.0 codec. The
// expected bytes are written out by hand from the spec's offset tables, not
// produced by the encoders under test.

#include "gw/ouch.hpp"
#include "gw/soupbin.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <string>
#include <vector>

using namespace gw;

namespace {
using Bytes = std::vector<std::uint8_t>;

void append(Bytes &b, std::initializer_list<int> v) {
  for (int x : v)
    b.push_back(static_cast<std::uint8_t>(x));
}
void appendText(Bytes &b, const char *s, std::size_t width) {
  const std::size_t n = std::strlen(s);
  for (std::size_t i = 0; i < width; ++i)
    b.push_back(static_cast<std::uint8_t>(i < n ? s[i] : ' '));
}

// Enter Order per OUCH 5.0 section 2.1: user ref 7, buy 300 AAPL at
// $190.0100, Day, ClOrdID "ABC".
Bytes enterOrderBytes() {
  Bytes b;
  append(b, {'O', 0, 0, 0, 7, 'B', 0, 0, 0x01, 0x2C}); // ref 7, B, 300 shares
  appendText(b, "AAPL", 8);
  append(b, {0, 0, 0, 0, 0, 0x1C, 0xFE, 0x44}); // 1,900,100 = $190.0100
  append(b, {'0', 'Y', 'P', 'N', 'N'});
  appendText(b, "ABC", 14);
  append(b, {0, 0}); // no appendage
  return b;
}

struct Capture {
  std::vector<ouch::EnterOrder> enters;
  std::vector<ouch::ReplaceOrder> replaces;
  std::vector<ouch::CancelOrder> cancels;
  std::vector<ouch::OrderEntryToggle> toggles;
  void onEnter(const ouch::EnterOrder &x) { enters.push_back(x); }
  void onReplace(const ouch::ReplaceOrder &x) { replaces.push_back(x); }
  void onCancel(const ouch::CancelOrder &x) { cancels.push_back(x); }
  void onToggle(const ouch::OrderEntryToggle &x) { toggles.push_back(x); }
  int queries = 0;
  void onQuery() { ++queries; }
};

ouch::Decode decode(const Bytes &b, Capture &c) {
  return ouch::decodeInbound(b.data(), b.size(), c);
}
} // namespace

// ---- SoupBinTCP ------------------------------------------------------------

TEST(SoupBin, LoginRequestLayout) {
  std::uint8_t b[64];
  const std::size_t n = soup::writeLoginRequest(b, "TRADER", "pw", "", 42);
  ASSERT_EQ(n, 49u);
  EXPECT_EQ(b[0], 0);
  EXPECT_EQ(b[1], 47); // length counts the type byte and the payload
  EXPECT_EQ(b[2], 'L');
  EXPECT_EQ(std::string(reinterpret_cast<char *>(b + 3), 6), "TRADER");
  EXPECT_EQ(std::string(reinterpret_cast<char *>(b + 9), 10), "pw        ");
  EXPECT_EQ(std::string(reinterpret_cast<char *>(b + 19), 10), "          ");
  EXPECT_EQ(std::string(reinterpret_cast<char *>(b + 29), 20),
            "                  42");

  soup::Packet p;
  std::size_t used;
  ASSERT_EQ(soup::nextPacket(b, n, 100, p, used), soup::Frame::Ok);
  soup::LoginRequest r;
  ASSERT_TRUE(soup::parseLoginRequest(p, r));
  EXPECT_EQ(r.username, "TRADER");
  EXPECT_EQ(r.password, "pw");
  EXPECT_TRUE(r.session.empty());
  EXPECT_EQ(r.sequence, 42u);
}

TEST(SoupBin, LoginAcceptedLayout) {
  std::uint8_t b[64];
  ASSERT_EQ(soup::writeLoginAccepted(b, "GOX1", 1234), 33u);
  const Bytes expect = [] {
    Bytes e{0, 31, 'A'};
    appendText(e, "      GOX1", 10); // session left-padded
    appendText(e, "                1234", 20);
    return e;
  }();
  EXPECT_EQ(Bytes(b, b + 33), expect);
}

TEST(SoupBin, LoginRejectedAndHeartbeats) {
  std::uint8_t b[8];
  ASSERT_EQ(soup::writeLoginRejected(b, 'A'), 4u);
  EXPECT_EQ(Bytes(b, b + 4), (Bytes{0, 2, 'J', 'A'}));
  ASSERT_EQ(soup::writePacket(b, soup::type::ServerHeartbeat, nullptr, 0), 3u);
  EXPECT_EQ(Bytes(b, b + 3), (Bytes{0, 1, 'H'}));
  ASSERT_EQ(soup::writePacket(b, soup::type::ClientHeartbeat, nullptr, 0), 3u);
  EXPECT_EQ(Bytes(b, b + 3), (Bytes{0, 1, 'R'}));
}

TEST(SoupBin, SequencedDataWrapsMessage) {
  std::uint8_t b[16];
  const std::uint8_t msg[] = {'S', 1, 2, 3};
  ASSERT_EQ(soup::writePacket(b, soup::type::Sequenced, msg, 4), 7u);
  EXPECT_EQ(Bytes(b, b + 7), (Bytes{0, 5, 'S', 'S', 1, 2, 3}));
}

TEST(SoupBin, FramesSplitAndJoinedPackets) {
  // Three packets back to back, fed one byte at a time: every prefix must
  // say NeedMore until the packet is complete, then yield exactly it.
  Bytes stream{0, 1, 'H', 0, 3, 'U', 'x', 'y', 0, 1, 'R'};
  std::vector<char> types;
  Bytes buf;
  for (std::uint8_t byte : stream) {
    buf.push_back(byte);
    soup::Packet p;
    std::size_t used;
    while (soup::nextPacket(buf.data(), buf.size(), 100, p, used) ==
           soup::Frame::Ok) {
      types.push_back(p.type);
      if (p.type == 'U') {
        EXPECT_EQ(p.size, 2u);
        EXPECT_EQ(p.payload[0], 'x');
      }
      buf.erase(buf.begin(), buf.begin() + static_cast<long>(used));
    }
  }
  EXPECT_EQ(types, (std::vector<char>{'H', 'U', 'R'}));
  EXPECT_TRUE(buf.empty());
}

TEST(SoupBin, RejectsZeroAndOversizedLengths) {
  soup::Packet p;
  std::size_t used;
  const std::uint8_t zero[] = {0, 0, 'H'};
  EXPECT_EQ(soup::nextPacket(zero, 3, 100, p, used), soup::Frame::Error);
  const std::uint8_t big[] = {0x10, 0x00, 'U'};
  EXPECT_EQ(soup::nextPacket(big, 3, 100, p, used), soup::Frame::Error);
  const std::uint8_t one[] = {0};
  EXPECT_EQ(soup::nextPacket(one, 1, 100, p, used), soup::Frame::NeedMore);
}

TEST(SoupBin, LoginRequestValidation) {
  std::uint8_t b[64];
  soup::Packet p;
  std::size_t used;
  soup::LoginRequest r;
  soup::writeLoginRequest(b, "A", "B", "GOX1", 0);
  ASSERT_EQ(soup::nextPacket(b, 49, 100, p, used), soup::Frame::Ok);
  ASSERT_TRUE(soup::parseLoginRequest(p, r));
  EXPECT_EQ(r.session, "GOX1");
  b[48] = 'x'; // non-digit in the sequence number
  EXPECT_FALSE(soup::parseLoginRequest(p, r));
  p.size = 45; // short payload
  EXPECT_FALSE(soup::parseLoginRequest(p, r));
}

// ---- OUCH inbound ------------------------------------------------------------

TEST(OuchInbound, EnterOrderFields) {
  const Bytes b = enterOrderBytes();
  ASSERT_EQ(b.size(), ouch::len::EnterOrder);
  Capture c;
  ASSERT_EQ(decode(b, c), ouch::Decode::Ok);
  ASSERT_EQ(c.enters.size(), 1u);
  const ouch::EnterOrder &e = c.enters[0];
  EXPECT_EQ(e.userRef, 7u);
  EXPECT_EQ(e.side, 'B');
  EXPECT_EQ(e.quantity, 300u);
  EXPECT_EQ(std::string(e.symbol, 8), "AAPL    ");
  EXPECT_EQ(e.price, 1'900'100u);
  EXPECT_EQ(e.tif, '0');
  EXPECT_EQ(e.display, 'Y');
  EXPECT_EQ(e.capacity, 'P');
  EXPECT_EQ(std::string(e.clOrdId, 3), "ABC");
}

TEST(OuchInbound, EnterOrderEncoderMatchesSpecBytes) {
  std::uint8_t b[64];
  const std::size_t n = ouch::encodeEnterOrder(
      b, {7, 'B', 300, "AAPL", 1'900'100, ouch::tif::Day, "ABC"});
  EXPECT_EQ(Bytes(b, b + n), enterOrderBytes());
}

TEST(OuchInbound, EnterOrderWithAppendage) {
  Bytes b = enterOrderBytes();
  // Two TagValues: MinQty (tag 3, 4 bytes) and PostOnly (tag 12, 1 byte).
  b[45] = 0;
  b[46] = 9;
  append(b, {5, 3, 0, 0, 0, 100, 2, 12, 'P'});
  Capture c;
  EXPECT_EQ(decode(b, c), ouch::Decode::Ok);
  EXPECT_EQ(c.enters.size(), 1u);
}

TEST(OuchInbound, ReplaceOrderFields) {
  Bytes b;
  append(b, {'U', 0, 0, 0, 7, 0, 0, 0, 8, 0, 0, 0x01, 0xF4}); // 7 -> 8, 500
  append(b, {0, 0, 0, 0, 0, 0x1C, 0xFE, 0x44});
  append(b, {'3', 'Y', 'N'});
  appendText(b, "R1", 14);
  append(b, {0, 0});
  ASSERT_EQ(b.size(), ouch::len::ReplaceOrder);
  Capture c;
  ASSERT_EQ(decode(b, c), ouch::Decode::Ok);
  ASSERT_EQ(c.replaces.size(), 1u);
  EXPECT_EQ(c.replaces[0].origUserRef, 7u);
  EXPECT_EQ(c.replaces[0].userRef, 8u);
  EXPECT_EQ(c.replaces[0].quantity, 500u);
  EXPECT_EQ(c.replaces[0].price, 1'900'100u);
  EXPECT_EQ(c.replaces[0].tif, '3');

  std::uint8_t e[64];
  const std::size_t n = ouch::encodeReplaceOrder(e, 7, 8, 500, 1'900'100, '3');
  Bytes enc(e, e + n);
  std::memcpy(enc.data() + 24, "R1            ", 14); // encoder leaves ClOrdID blank
  EXPECT_EQ(enc, b);
}

TEST(OuchInbound, CancelWithAndWithoutAppendage) {
  Bytes b{'X', 0, 0, 0, 9, 0, 0, 0, 0};
  Capture c;
  ASSERT_EQ(decode(b, c), ouch::Decode::Ok);
  ASSERT_EQ(c.cancels.size(), 1u);
  EXPECT_EQ(c.cancels[0].userRef, 9u);
  EXPECT_EQ(c.cancels[0].quantity, 0u);
  append(b, {0, 3, 2, 28, 1}); // UserRefIdx = 1
  ASSERT_EQ(decode(b, c), ouch::Decode::Ok);
  EXPECT_EQ(c.cancels.size(), 2u);

  std::uint8_t e[16];
  ASSERT_EQ(ouch::encodeCancelOrder(e, 9, 0), 9u);
  EXPECT_EQ(Bytes(e, e + 9), (Bytes{'X', 0, 0, 0, 9, 0, 0, 0, 0}));
}

TEST(OuchInbound, DisableAndEnableOrderEntry) {
  Bytes d{'D', 0, 0, 0, 3, ' ', ' ', ' ', ' ', 0, 0};
  Capture c;
  ASSERT_EQ(decode(d, c), ouch::Decode::Ok);
  d[0] = 'E';
  d[4] = 4;
  ASSERT_EQ(decode(d, c), ouch::Decode::Ok);
  ASSERT_EQ(c.toggles.size(), 2u);
  EXPECT_EQ(c.toggles[0].type, 'D');
  EXPECT_EQ(c.toggles[0].userRef, 3u);
  EXPECT_EQ(c.toggles[1].type, 'E');
  std::uint8_t e[16];
  ASSERT_EQ(ouch::encodeToggle(e, 'E', 4), 11u);
  EXPECT_EQ(Bytes(e, e + 11), d);
}

TEST(OuchInbound, EveryTruncationIsRejected) {
  const Bytes full = enterOrderBytes();
  for (std::size_t n = 0; n < full.size(); ++n) {
    Capture c;
    const ouch::Decode d = ouch::decodeInbound(full.data(), n, c);
    EXPECT_NE(d, ouch::Decode::Ok) << "length " << n;
    EXPECT_TRUE(c.enters.empty());
  }
  const Bytes cancel{'X', 0, 0, 0, 9, 0, 0, 0, 0};
  for (std::size_t n = 1; n < cancel.size(); ++n) {
    Capture c;
    EXPECT_EQ(ouch::decodeInbound(cancel.data(), n, c), ouch::Decode::Truncated);
  }
}

TEST(OuchInbound, MalformedAppendagesAreRejected) {
  Capture c;
  Bytes b = enterOrderBytes();
  b.push_back(0); // a trailing byte the appendage length does not cover
  EXPECT_EQ(decode(b, c), ouch::Decode::BadAppendage);
  b = enterOrderBytes();
  b[46] = 4; // claims 4 appendage bytes, none follow
  EXPECT_EQ(decode(b, c), ouch::Decode::BadAppendage);
  b = enterOrderBytes();
  b[46] = 3;
  append(b, {5, 3, 0}); // TagValue says 5 bytes, only 2 left
  EXPECT_EQ(decode(b, c), ouch::Decode::BadAppendage);
  b = enterOrderBytes();
  b[46] = 1;
  append(b, {0}); // TagValue of length 0 has no tag
  EXPECT_EQ(decode(b, c), ouch::Decode::BadAppendage);
  EXPECT_TRUE(c.enters.empty());
}

TEST(OuchInbound, AccountQuery) {
  Capture c;
  EXPECT_EQ(decode(Bytes{'Q'}, c), ouch::Decode::Ok);
  EXPECT_EQ(decode(Bytes{'Q', 0, 0}, c), ouch::Decode::Ok);
  EXPECT_EQ(decode(Bytes{'Q', 0, 5}, c), ouch::Decode::BadAppendage);
  EXPECT_EQ(c.queries, 2);
  std::uint8_t b[16];
  ASSERT_EQ(ouch::encodeQueryResponse(b, 7, 42), 13u);
  EXPECT_EQ(Bytes(b, b + 13), (Bytes{'Q', 0, 0, 0, 0, 0, 0, 0, 7, 0, 0, 0, 42}));
}

TEST(OuchInbound, UnknownAndEmpty) {
  Capture c;
  const Bytes m{'M', 0, 0, 0, 1, 'S', 0, 0, 0, 0, 0, 0}; // Modify: valid OUCH, not handled
  EXPECT_EQ(decode(m, c), ouch::Decode::Unknown);
  EXPECT_EQ(ouch::decodeInbound(m.data(), 0, c), ouch::Decode::Empty);
}

// ---- OUCH outbound -----------------------------------------------------------

TEST(OuchOutbound, SystemEvent) {
  std::uint8_t b[16];
  ASSERT_EQ(ouch::encodeSystemEvent(b, 0x0102030405060708ull, 'S'), 10u);
  EXPECT_EQ(Bytes(b, b + 10), (Bytes{'S', 1, 2, 3, 4, 5, 6, 7, 8, 'S'}));
}

TEST(OuchOutbound, AcceptedLayout) {
  std::uint8_t b[80];
  const ouch::Accepted a{1, 7, 'B', 300, symbolKey("AAPL"), 1'900'100, '0',
                         'Y', 0x0A0B, 'P', 'N', 'N', 'L', "ABC           "};
  ASSERT_EQ(ouch::encodeAccepted(b, a), 64u);
  Bytes e;
  append(e, {'A', 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 7, 'B', 0, 0, 0x01, 0x2C});
  appendText(e, "AAPL", 8);
  append(e, {0, 0, 0, 0, 0, 0x1C, 0xFE, 0x44, '0', 'Y'});
  append(e, {0, 0, 0, 0, 0, 0, 0x0A, 0x0B, 'P', 'N', 'N', 'L'});
  appendText(e, "ABC", 14);
  append(e, {0, 0});
  EXPECT_EQ(Bytes(b, b + 64), e);

  ouch::Response r;
  ASSERT_TRUE(ouch::decodeOutbound(b, 64, r));
  EXPECT_EQ(r.type, 'A');
  EXPECT_EQ(r.userRef, 7u);
  EXPECT_EQ(r.quantity, 300u);
  EXPECT_EQ(r.price, 1'900'100u);
  EXPECT_EQ(r.orderRef, 0x0A0Bu);
  EXPECT_EQ(r.state, 'L');
  EXPECT_EQ(r.symbol, symbolKey("AAPL"));
}

TEST(OuchOutbound, ReplacedLayout) {
  std::uint8_t b[80];
  const ouch::Replaced x{2, 7, 8, 'S', 400, symbolKey("MSFT"), 4'200'000, '0',
                         'Y', 9, 'P', 'N', 'N', 'L', "R1            "};
  ASSERT_EQ(ouch::encodeReplaced(b, x), 68u);
  Bytes e;
  append(e, {'U', 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 7, 0, 0, 0, 8, 'S'});
  append(e, {0, 0, 0x01, 0x90});
  appendText(e, "MSFT", 8);
  append(e, {0, 0, 0, 0, 0, 0x40, 0x16, 0x40, '0', 'Y'}); // 4,200,000
  append(e, {0, 0, 0, 0, 0, 0, 0, 9, 'P', 'N', 'N', 'L'});
  appendText(e, "R1", 14);
  append(e, {0, 0});
  EXPECT_EQ(Bytes(b, b + 68), e);
  ouch::Response r;
  ASSERT_TRUE(ouch::decodeOutbound(b, 68, r));
  EXPECT_EQ(r.origUserRef, 7u);
  EXPECT_EQ(r.userRef, 8u);
  EXPECT_EQ(r.quantity, 400u);
}

TEST(OuchOutbound, CanceledLayout) {
  std::uint8_t b[32];
  ASSERT_EQ(ouch::encodeCanceled(b, 3, 7, 250, 'U'), 18u);
  EXPECT_EQ(Bytes(b, b + 18), (Bytes{'C', 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, 7, 0,
                                     0, 0, 250, 'U'}));
  ouch::Response r;
  ASSERT_TRUE(ouch::decodeOutbound(b, 18, r));
  EXPECT_EQ(r.quantity, 250u);
  EXPECT_EQ(r.reason, 'U');
}

TEST(OuchOutbound, ExecutedLayout) {
  std::uint8_t b[48];
  ASSERT_EQ(ouch::encodeExecuted(b, 4, 7, 100, 1'900'100, 'R', 77), 36u);
  Bytes e;
  append(e, {'E', 0, 0, 0, 0, 0, 0, 0, 4, 0, 0, 0, 7, 0, 0, 0, 100});
  append(e, {0, 0, 0, 0, 0, 0x1C, 0xFE, 0x44, 'R'});
  append(e, {0, 0, 0, 0, 0, 0, 0, 77, 0, 0});
  EXPECT_EQ(Bytes(b, b + 36), e);
  ouch::Response r;
  ASSERT_TRUE(ouch::decodeOutbound(b, 36, r));
  EXPECT_EQ(r.liquidity, 'R');
  EXPECT_EQ(r.match, 77u);
}

TEST(OuchOutbound, RejectedLayout) {
  std::uint8_t b[32];
  ASSERT_EQ(ouch::encodeRejected(b, 5, 7, 0x0026, "ABC           "), 29u);
  Bytes e;
  append(e, {'J', 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0, 7, 0x00, 0x26});
  appendText(e, "ABC", 14);
  EXPECT_EQ(Bytes(b, b + 29), e);
  ouch::Response r;
  ASSERT_TRUE(ouch::decodeOutbound(b, 29, r));
  EXPECT_EQ(r.rejectCode, 0x0026);
}

TEST(OuchOutbound, ToggleResponses) {
  std::uint8_t b[32];
  ASSERT_EQ(ouch::encodeToggleResponse(b, 'G', 6, 3, "    "), 19u);
  EXPECT_EQ(Bytes(b, b + 19), (Bytes{'G', 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 3,
                                     ' ', ' ', ' ', ' ', 0, 0}));
}

TEST(OuchOutbound, ShortResponsesAreRefused) {
  std::uint8_t b[80];
  const std::size_t n = ouch::encodeExecuted(b, 4, 7, 100, 1, 'R', 77);
  ouch::Response r;
  for (std::size_t k = 0; k < n; ++k)
    EXPECT_FALSE(ouch::decodeOutbound(b, k, r)) << k;
}
