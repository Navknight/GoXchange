// End to end over real loopback TCP: the gateway's threads (acceptor,
// session, engine), SoupBinTCP login, heartbeats and recovery, and OUCH
// orders between two clients. Run under ThreadSanitizer as well.

#include "gw/client.hpp"
#include "gw/server.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>

using namespace gw;

namespace {
constexpr std::uint64_t P = 190'0000;

GatewayConfig testConfig() {
  GatewayConfig c = demoConfig();
  c.port = 0;
  c.accounts[2].limits.ratePerSec = 10'000'000; // LOAD: no throttle
  c.accounts[2].limits.burst = 1'000'000;
  for (auto &a : c.accounts) {
    a.maxOrders = 1u << 14;
    a.journalSlots = 1u << 16;
  }
  c.maxOrdersPerBook = 1u << 14;
  return c;
}

struct Running {
  explicit Running(GatewayConfig c = testConfig()) : gw(std::move(c)) {
    std::string err;
    EXPECT_TRUE(gw.start(&err)) << err;
  }
  bool login(Client &c, const char *user, std::uint64_t seq = 1) {
    // A previous connection of the same account may still be cancelling
    // its orders; the gateway answers 'S' until it is done.
    for (int i = 0; i < 50; ++i) {
      if (c.connect("127.0.0.1", gw.port(), user, "secret", seq))
        return true;
      if (c.loginReject() != soup::kSessionNotAvailable)
        return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  }
  Gateway gw;
};

void send(Client &c, const std::uint8_t *b, std::size_t n) {
  ASSERT_TRUE(c.send(b, n));
}
void enter(Client &c, std::uint32_t ref, char side, std::uint32_t qty,
           std::uint64_t price, const char *sym = "AAPL") {
  std::uint8_t b[64];
  send(c, b, ouch::encodeEnterOrder(b, {ref, side, qty, sym, price}));
}
ouch::Response next(Client &c, int ms = 2000) {
  ouch::Response r;
  EXPECT_TRUE(c.next(r, ms)) << "no response";
  return r;
}
} // namespace

TEST(Gateway, LoginAndTrade) {
  Running g;
  Client maker, trader;
  ASSERT_TRUE(g.login(maker, "MAKER"));
  ASSERT_TRUE(g.login(trader, "trader")); // case-insensitive, per the spec
  EXPECT_EQ(trader.session(), "GOX1");
  EXPECT_EQ(trader.nextSeq(), 1u);

  enter(maker, 1, 'S', 300, P);
  EXPECT_EQ(next(maker).type, 'A');
  enter(trader, 1, 'B', 100, P);
  const ouch::Response a = next(trader), e = next(trader), m = next(maker);
  EXPECT_EQ(a.type, 'A');
  EXPECT_EQ(e.type, 'E');
  EXPECT_EQ(e.quantity, 100u);
  EXPECT_EQ(e.price, P);
  EXPECT_EQ(m.type, 'E');
  EXPECT_EQ(m.match, e.match);
  EXPECT_EQ(trader.nextSeq(), 3u);
}

TEST(Gateway, LoginRejects) {
  Running g;
  Client c, d;
  EXPECT_FALSE(c.connect("127.0.0.1", g.gw.port(), "TRADER", "wrong"));
  EXPECT_EQ(c.loginReject(), soup::kNotAuthorized);
  EXPECT_FALSE(c.connect("127.0.0.1", g.gw.port(), "TRADER", "secret", 1, "OTHER"));
  EXPECT_EQ(c.loginReject(), soup::kSessionNotAvailable);
  ASSERT_TRUE(g.login(c, "TRADER"));
  EXPECT_FALSE(d.connect("127.0.0.1", g.gw.port(), "TRADER", "secret"));
  EXPECT_EQ(d.loginReject(), soup::kSessionNotAvailable); // already connected
  EXPECT_FALSE(d.connect("127.0.0.1", g.gw.port(), "MAKER", "secret", 5));
  EXPECT_EQ(d.loginReject(), soup::kSessionNotAvailable); // seq 5 not sent yet
}

TEST(Gateway, RiskRejectOverTheWire) {
  Running g;
  Client t;
  ASSERT_TRUE(g.login(t, "TRADER"));
  enter(t, 1, 'B', 100, 250'0000); // 31% above the reference
  const ouch::Response r = next(t);
  EXPECT_EQ(r.type, 'J');
  EXPECT_EQ(r.userRef, 1u);
  EXPECT_EQ(r.rejectCode, static_cast<std::uint16_t>(Reject::FatFinger));
}

TEST(Gateway, KillSwitchPullsRestingOrders) {
  Running g;
  Client maker, trader;
  ASSERT_TRUE(g.login(maker, "MAKER"));
  ASSERT_TRUE(g.login(trader, "TRADER"));
  enter(trader, 1, 'B', 100, P);
  enter(trader, 2, 'B', 200, P - 100);
  EXPECT_EQ(next(trader).type, 'A');
  EXPECT_EQ(next(trader).type, 'A');
  std::uint8_t b[16];
  send(trader, b, ouch::encodeToggle(b, 'D', 3));
  EXPECT_EQ(next(trader).type, 'G');
  std::uint32_t canceled = 0;
  for (int i = 0; i < 2; ++i) {
    const ouch::Response c = next(trader);
    EXPECT_EQ(c.type, 'C');
    canceled += c.quantity;
  }
  EXPECT_EQ(canceled, 300u);
  // Nothing of ours is left to hit: the maker's sell rests untouched.
  enter(maker, 1, 'S', 100, P - 100);
  EXPECT_EQ(next(maker).type, 'A');
  ouch::Response none;
  EXPECT_FALSE(maker.next(none, 200));
  enter(trader, 4, 'B', 100, P);
  const ouch::Response j = next(trader);
  EXPECT_EQ(j.type, 'J');
  EXPECT_EQ(j.rejectCode, static_cast<std::uint16_t>(Reject::KillSwitch));
}

TEST(Gateway, GlobalKillSwitch) {
  Running g;
  Client t;
  ASSERT_TRUE(g.login(t, "TRADER"));
  enter(t, 1, 'B', 100, P);
  EXPECT_EQ(next(t).type, 'A');
  g.gw.setKillAll(true);
  const ouch::Response c = next(t);
  EXPECT_EQ(c.type, 'C');
  EXPECT_EQ(c.reason, 'S');
  enter(t, 2, 'B', 100, P);
  EXPECT_EQ(next(t).rejectCode, static_cast<std::uint16_t>(Reject::KillSwitch));
  g.gw.setKillAll(false);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  enter(t, 3, 'B', 100, P);
  EXPECT_EQ(next(t).type, 'A');
}

TEST(Gateway, MalformedPacketDropsTheClient) {
  Running g;
  Client t;
  ASSERT_TRUE(g.login(t, "TRADER"));
  const std::uint8_t zeroLength[] = {0, 0};
  ASSERT_TRUE(t.sendRaw(zeroLength, 2));
  ouch::Response r;
  EXPECT_FALSE(t.next(r, 2000));
  EXPECT_FALSE(t.connected());

  ASSERT_TRUE(g.login(t, "TRADER", 0));
  std::uint8_t b[64];
  const std::size_t n = ouch::encodeEnterOrder(b, {1, 'B', 100, "AAPL", P});
  ASSERT_TRUE(t.send(b, n - 5)); // truncated Enter Order inside a valid packet
  EXPECT_FALSE(t.next(r, 2000));
  EXPECT_FALSE(t.connected());
  EXPECT_GE(g.gw.stats().protocolErrors.load(), 2u);
}

TEST(Gateway, ReconnectReplaysWhatWasMissed) {
  Running g;
  Client t;
  ASSERT_TRUE(g.login(t, "TRADER"));
  enter(t, 1, 'B', 100, P);
  enter(t, 2, 'S', 50, P + 1000);
  EXPECT_EQ(next(t).type, 'A');
  EXPECT_EQ(next(t).type, 'A');
  const std::uint64_t resume = t.nextSeq(); // 3
  t.close(); // connection lost: the gateway cancels both orders
  ASSERT_TRUE(g.login(t, "TRADER", resume));
  EXPECT_EQ(t.nextSeq(), resume);
  const ouch::Response a = next(t), b = next(t);
  EXPECT_EQ(a.type, 'C');
  EXPECT_EQ(b.type, 'C');
  EXPECT_EQ(a.reason, 'S');
  EXPECT_EQ(a.quantity + b.quantity, 150u);
  EXPECT_EQ(t.nextSeq(), resume + 2);

  // From the start: the whole session again, in order.
  Client again;
  t.close();
  ASSERT_TRUE(g.login(again, "TRADER", 1));
  std::string seen;
  ouch::Response r;
  while (again.next(r, 300))
    seen += r.type;
  EXPECT_EQ(seen, "AACC");
  // UserRefNum stays strictly increasing across connections.
  enter(again, 2, 'B', 100, P);
  EXPECT_FALSE(again.next(r, 200)); // a resend: ignored
}

TEST(Gateway, HeartbeatsAndIdleTimeout) {
  GatewayConfig c = testConfig();
  c.heartbeatNs = 50'000'000;
  c.idleTimeoutNs = 400'000'000;
  Running g(c);
  // A raw socket that logs in and then says nothing.
  Client probe;
  ASSERT_TRUE(g.login(probe, "TRADER"));
  int beats = 0;
  std::uint8_t buf[256];
  for (;;) {
    pollfd p{probe.fd(), POLLIN, 0};
    if (::poll(&p, 1, 2000) <= 0)
      break;
    const ssize_t n = ::recv(probe.fd(), buf, sizeof buf, 0);
    if (n <= 0)
      break; // dropped for silence
    for (ssize_t i = 0; i + 2 < n; i += 3)
      beats += buf[i] == 0 && buf[i + 1] == 1 && buf[i + 2] == 'H';
  }
  EXPECT_GE(beats, 3);
  EXPECT_GE(g.gw.stats().timeouts.load(), 1u);
}

TEST(Gateway, ManyOrdersInFlight) {
  Running g;
  Client c;
  ASSERT_TRUE(g.login(c, "LOAD"));
  constexpr std::uint32_t kOrders = 20'000, kBatch = 1'000;
  std::uint32_t accepted = 0, canceled = 0;
  ouch::Response r;
  std::uint8_t b[64];
  // Batches of orders in flight at once; the client is single-threaded.
  for (std::uint32_t i = 1; i <= kOrders; ++i) {
    c.send(b, ouch::encodeEnterOrder(b, {2 * i - 1, 'B', 10, "MSFT",
                                         420'0000 - (i % 50)}));
    c.send(b, ouch::encodeCancelOrder(b, 2 * i - 1, 0));
    if (i % kBatch == 0)
      while (accepted + canceled < 2 * i && c.next(r, 5000)) {
        accepted += r.type == 'A';
        canceled += r.type == 'C';
      }
  }
  EXPECT_EQ(accepted, kOrders);
  EXPECT_EQ(canceled, kOrders);
}
