// bench_gateway: gateway-internal latency per order, in process, no sockets.
//
// What one sample covers: a SoupBinTCP packet holding an OUCH message is in
// a receive buffer; the clock starts; the packet is framed, the OUCH message
// decoded, the risk checks run (or are skipped), the order goes to the
// matching engine, the engine's response is encoded as an OUCH message into
// the journal and wrapped as a SoupBinTCP packet into the send buffer; the
// clock stops. No system calls are inside the timed region, so this is the
// gateway's own cost, not network latency.
//
// Modes:
//   inline    session logic and matcher on one thread, in one call stack.
//   threaded  as gw_server runs it: the session thread pushes the order into
//             the MPSC queue, the engine thread (another core) matches and
//             pushes the event into an SPSC queue, the session thread pops
//             and encodes. One order in flight at a time.
// Each mode runs with risk on and risk off. Orders are passive limit orders
// (they rest) followed by a cancel; both are timed and reported separately.
// A background of resting orders from another account keeps the book
// non-empty. Timing: lfence+rdtsc around each sample, timer cost subtracted.
//
// usage: bench_gateway [orders] [session_core] [engine_core]

#include "gw/exchange.hpp"
#include "gw/session.hpp"
#include "gw/soupbin.hpp"
#include "gw_inline.hpp"
#include "lob/engine.hpp"
#include "lob/mpsc_queue.hpp"
#include "lob/spsc_queue.hpp"
#include "timing.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

namespace {
constexpr std::uint64_t kRef = 190'0000;

std::vector<gw::SymbolConfig> symbols() {
  return {{"AAPL", kRef}, {"MSFT", 420'0000}, {"NVDA", 130'0000}};
}

std::vector<gw::Account::Config> accounts(bool risk) {
  std::vector<gw::Account::Config> v(2);
  for (auto &a : v) {
    a.riskEnabled = risk;
    a.limits.ratePerSec = 2'000'000'000; // never the binding limit here
    a.limits.burst = 2'000'000'000;
    a.limits.maxSymbolPosition = 1'000'000'000;
    a.limits.maxTotalPosition = 1'000'000'000;
    a.maxOrders = 1u << 16;
    a.journalSlots = 1u << 16;
  }
  return v;
}

// Pre-built SoupBinTCP packets: enter i rests, cancel i pulls it.
struct Packets {
  std::vector<std::uint8_t> enter, cancel;
  std::size_t enterLen = 0, cancelLen = 0;
};

Packets build(std::size_t n, std::uint32_t firstRef) {
  Packets p;
  std::uint8_t msg[64], pkt[80];
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint32_t ref = firstRef + static_cast<std::uint32_t>(i);
    // Bids from 10c to 2.10 below the reference: never cross the
    // background offers, spread over 21 price levels.
    const std::uint64_t price = kRef - 1'000 - (i % 21) * 1'000;
    std::size_t m = gw::ouch::encodeEnterOrder(msg, {ref, 'B', 100, "AAPL", price});
    std::size_t k = gw::soup::writePacket(pkt, gw::soup::type::Unsequenced, msg, m);
    p.enter.insert(p.enter.end(), pkt, pkt + k);
    p.enterLen = k;
    m = gw::ouch::encodeCancelOrder(msg, ref, 0);
    k = gw::soup::writePacket(pkt, gw::soup::type::Unsequenced, msg, m);
    p.cancel.insert(p.cancel.end(), pkt, pkt + k);
    p.cancelLen = k;
  }
  return p;
}

// Journal -> SoupBinTCP packets in a send buffer, as the session thread does.
struct Outbox {
  std::vector<std::uint8_t> buf = std::vector<std::uint8_t>(1 << 16);
  std::uint64_t sent = 1;
  void flush(gw::Journal &j) {
    std::size_t len = 0;
    while (sent < j.nextSeq()) {
      std::size_t n;
      const std::uint8_t *m = j.at(sent++, n);
      len += gw::soup::writePacket(buf.data() + len, gw::soup::type::Sequenced, m, n);
    }
    bench::doNotOptimize(len);
  }
};

void background(gw::Inline &ex) {
  // 2,000 resting offers from the other account above the reference.
  for (std::uint32_t i = 0; i < 2'000; ++i)
    ex.enter(1, i + 1, 'S', 100, "AAPL", kRef + 1'000 + (i % 40) * 500);
  ex.responses(1);
}

struct Result {
  bench::Summary enter, cancel;
};

Result runInline(bool risk, std::size_t n) {
  gw::Inline ex(symbols(), accounts(risk));
  background(ex);
  const Packets p = build(n, 1);
  gw::Account &acct = *ex.accounts[0];
  gw::Inline::Send send{&ex};
  Outbox out;
  const std::uint64_t overhead = bench::timerOverhead();
  std::vector<std::uint64_t> te(n), tc(n);
  auto one = [&](const std::uint8_t *pkt, std::size_t len) {
    gw::soup::Packet sp{};
    std::size_t used;
    gw::soup::nextPacket(pkt, len, 1 + gw::ouch::len::MaxInbound, sp, used);
    acct.onMessage(sp.payload, sp.size, ex.now, send);
    out.flush(acct.journal());
  };
  for (std::size_t i = 0; i < n; ++i) {
    std::uint64_t t0 = bench::nowFenced();
    one(&p.enter[i * p.enterLen], p.enterLen);
    te[i] = bench::nowFenced() - t0;
    t0 = bench::nowFenced();
    one(&p.cancel[i * p.cancelLen], p.cancelLen);
    tc[i] = bench::nowFenced() - t0;
    ex.now += 1'000;
  }
  if (acct.stats().accepted != n || acct.stats().canceled != n)
    std::fprintf(stderr, "inline: unexpected responses\n");
  return {bench::summarize(te, overhead), bench::summarize(tc, overhead)};
}

// The gateway's threading, without its sockets.
Result runThreaded(bool risk, std::size_t n, int engineCore) {
  using Out = lob::SpscQueue<gw::Event, 1u << 16>;
  struct Sink {
    Out *out;
    void operator()(std::uint16_t, const gw::Event &e) const {
      while (!out->tryPush(e))
        lob::cpuRelax();
    }
  };
  auto out = std::make_unique<Out>();
  auto in = std::make_unique<lob::MpscQueue<gw::Command, 1u << 16>>();
  const auto syms = symbols();
  auto cfgs = accounts(risk);
  gw::Account acct(cfgs[0], syms, 0);
  gw::Matcher<Sink> matcher(syms.size(), 1u << 16, 2, 1u << 16, Sink{out.get()});
  std::atomic<bool> run{true};
  std::thread engine([&] {
    lob::pinThisThread(engineCore);
    gw::Command c;
    while (run.load(std::memory_order_relaxed))
      if (in->tryPop(c))
        matcher.process(c);
      else
        lob::cpuRelax();
  });
  auto send = [&](const gw::Command &c) {
    while (!in->tryPush(c))
      lob::cpuRelax();
  };
  // Background offers from account 1, straight into the engine.
  for (std::uint32_t i = 0; i < 2'000; ++i) {
    gw::Command c;
    c.account = 1;
    c.side = lob::Side::Sell;
    c.handle = i;
    c.quantity = 100;
    c.price = kRef + 1'000 + (i % 40) * 500;
    send(c);
  }
  gw::Event e;
  for (int got = 0; got < 2'000;) // their Accepted events
    got += out->tryPop(e);

  const Packets p = build(n, 1);
  Outbox ob;
  std::uint64_t now = 1;
  const std::uint64_t overhead = bench::timerOverhead();
  std::vector<std::uint64_t> te(n), tc(n);
  auto one = [&](const std::uint8_t *pkt, std::size_t len) {
    gw::soup::Packet sp{};
    std::size_t used;
    gw::soup::nextPacket(pkt, len, 1 + gw::ouch::len::MaxInbound, sp, used);
    acct.onMessage(sp.payload, sp.size, now, send);
    while (!out->tryPop(e))
      lob::cpuRelax();
    acct.onEvent(e, now);
    ob.flush(acct.journal());
  };
  for (std::size_t i = 0; i < n; ++i) {
    std::uint64_t t0 = bench::nowFenced();
    one(&p.enter[i * p.enterLen], p.enterLen);
    te[i] = bench::nowFenced() - t0;
    t0 = bench::nowFenced();
    one(&p.cancel[i * p.cancelLen], p.cancelLen);
    tc[i] = bench::nowFenced() - t0;
    now += 1'000;
  }
  run = false;
  engine.join();
  if (acct.stats().accepted != n || acct.stats().canceled != n)
    std::fprintf(stderr, "threaded: unexpected responses\n");
  return {bench::summarize(te, overhead), bench::summarize(tc, overhead)};
}
// The risk checks alone: check() then release() of the reservation, so the
// state stays put, averaged over a batch (one call is too short to time).
double riskCheckNs(std::size_t n) {
  gw::RiskLimits l = accounts(true)[0].limits;
  gw::RiskState rs(l, {kRef, 420'0000, 130'0000}, 1);
  std::uint64_t admitted = 0;
  const std::uint64_t t0 = bench::nowFenced();
  for (std::size_t i = 0; i < n; ++i) {
    const gw::OrderTerms o{static_cast<std::uint16_t>(i % 3), lob::Side::Buy, 100,
                           kRef - (i % 21) * 1'000, 100};
    if (rs.check(o, 1 + i) == gw::Reject::None) {
      ++admitted;
      rs.release(o.symbol, o.side, o.quantity);
    }
  }
  const std::uint64_t t1 = bench::nowFenced();
  bench::doNotOptimize(admitted);
  return static_cast<double>(t1 - t0) / bench::ticksPerNs() / static_cast<double>(n);
}
} // namespace

int main(int argc, char **argv) {
  const std::size_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1'000'000;
  const int core = argc > 2 ? std::atoi(argv[2]) : 2;
  const int engineCore = argc > 3 ? std::atoi(argv[3]) : 4;
  lob::pinThisThread(core);
  std::printf("bench_gateway: %zu orders (enter then cancel), session core %d, "
              "engine core %d, %.2f ticks/ns\n",
              n, core, engineCore, bench::ticksPerNs());
  // Untimed warm-up so the first timed row does not pay for page faults.
  runInline(true, n / 10 + 1);
  std::printf("risk check + release alone: %.1f ns per order (batch mean)\n",
              riskCheckNs(n * 10));
  bench::printLatencyHeader("latency (ns)");
  for (bool risk : {true, false}) {
    const Result r = runInline(risk, n);
    bench::printLatencyRow(std::string("inline enter, risk ") + (risk ? "on" : "off"), r.enter);
    bench::printLatencyRow(std::string("inline cancel, risk ") + (risk ? "on" : "off"), r.cancel);
  }
  for (bool risk : {true, false}) {
    const Result r = runThreaded(risk, n, engineCore);
    bench::printLatencyRow(std::string("threaded enter, risk ") + (risk ? "on" : "off"), r.enter);
    bench::printLatencyRow(std::string("threaded cancel, risk ") + (risk ? "on" : "off"), r.cancel);
  }
}
