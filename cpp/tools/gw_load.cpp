// gw_load: loopback load generator for gw_server. Logs in as LOAD and sends
// pairs of OUCH messages, an Enter Order (a passive bid that rests) and a
// Cancel for it, keeping up to --window pairs in flight. Reports:
//   throughput  inbound OUCH messages per second the gateway processed and
//               answered, from the first send to the last response;
//   round trip  Enter Order sent -> Order Accepted received, measured by this
//               client with rdtsc, through both kernels' loopback TCP.
// Loopback TCP is not an exchange network path: no NIC, no switch, no wire.
// Read these numbers as the cost of the gateway plus the kernel TCP stack on
// one machine. The client busy-polls its socket, as the gateway does.
//
// usage: gw_load [--port P] [--orders N] [--window W] [--core C]

#include "gw/client.hpp"
#include "gw/risk.hpp"
#include "lob/engine.hpp" // pinThisThread
#include "timing.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

int main(int argc, char **argv) {
  std::uint16_t port = 15000;
  std::uint32_t orders = 200'000, window = 64;
  int core = -1;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (i + 1 >= argc) {
      std::fprintf(stderr, "usage: gw_load [--port P] [--orders N] [--window W] [--core C]\n");
      return 2;
    }
    if (!std::strcmp(a, "--port"))
      port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
    else if (!std::strcmp(a, "--orders"))
      orders = static_cast<std::uint32_t>(std::atol(argv[++i]));
    else if (!std::strcmp(a, "--window"))
      window = static_cast<std::uint32_t>(std::atol(argv[++i]));
    else if (!std::strcmp(a, "--core"))
      core = std::atoi(argv[++i]);
  }
  lob::pinThisThread(core);
  gw::Client c;
  if (!c.connect("127.0.0.1", port, "LOAD", "secret", 0)) {
    std::fprintf(stderr, "gw_load: login failed on port %u\n", port);
    return 1;
  }
  c.setBusyPoll(true); // like the gateway's session threads
  const std::uint32_t base = c.nextUserRef();
  if (base == 0)
    return 1;
  const double perNs = bench::ticksPerNs();

  std::vector<std::uint64_t> sentAt(orders);
  bench::Histogram rtt;
  std::uint32_t sent = 0, accepted = 0, canceled = 0, rejected = 0;
  std::uint8_t b[64];
  gw::ouch::Response r;
  const auto t0 = std::chrono::steady_clock::now();
  while (canceled + rejected < orders) {
    // Keep `window` pairs in flight.
    while (sent < orders && sent - (canceled + rejected) < window) {
      const std::uint32_t ref = base + sent;
      sentAt[sent] = bench::now();
      // Bids 1c to 2.00 below MSFT's reference: they rest, never trade.
      c.send(b, gw::ouch::encodeEnterOrder(
                    b, {ref, 'B', 100, "MSFT", 420'0000 - 100 - (sent % 200) * 100}));
      c.send(b, gw::ouch::encodeCancelOrder(b, ref, 0));
      ++sent;
    }
    if (!c.next(r, 5'000)) {
      std::fprintf(stderr, "gw_load: timed out after %u of %u\n", canceled, orders);
      return 1;
    }
    if (r.type == 'A') {
      rtt.record(bench::now() - sentAt[r.userRef - base]);
      ++accepted;
    } else if (r.type == 'C') {
      ++canceled;
    } else if (r.type == 'J') {
      ++rejected; // its cancel finds no order and gets no answer
      if (rejected == 1)
        std::fprintf(stderr, "gw_load: first reject: %s (start gw_server with "
                             "--rate/--burst high enough, or --no-risk)\n",
                     gw::rejectName(r.rejectCode));
    }
  }
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("gw_load: %u enter+cancel pairs, window %u, client core %d\n", orders,
              window, core);
  std::printf("accepted %u, canceled %u, rejected %u in %.3f s\n", accepted,
              canceled, rejected, secs);
  std::printf("throughput: %.0f inbound messages/s (%.0f orders/s)\n",
              2.0 * orders / secs, orders / secs);
  auto ns = [&](double q) { return static_cast<double>(rtt.percentile(q)) / perNs; };
  std::printf("round trip enter->accepted (ns): p50 %.0f  p90 %.0f  p99 %.0f  "
              "p99.9 %.0f  max %.0f\n",
              ns(0.50), ns(0.90), ns(0.99), ns(0.999),
              static_cast<double>(rtt.max()) / perNs);
}
