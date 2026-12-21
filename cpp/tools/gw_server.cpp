// gw_server: the order-entry gateway as a process. SoupBinTCP + OUCH 5.0 on
// a TCP port, the demo accounts and symbols from gw::demoConfig(), the risk
// limits from the flags. SIGUSR1 trips the gateway-wide kill switch,
// SIGUSR2 releases it, SIGINT/SIGTERM stop the gateway.

#include "gw/server.hpp"
#include "gw_flags.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace {
volatile std::sig_atomic_t gStop = 0;
gw::Gateway *gGateway = nullptr;

void onSignal(int sig) {
  if (sig == SIGUSR1 || sig == SIGUSR2) {
    if (gGateway)
      gGateway->setKillAll(sig == SIGUSR1); // a relaxed atomic store
    return;
  }
  gStop = 1;
}

std::vector<int> parseCores(const char *s) {
  std::vector<int> v;
  std::stringstream ss(s);
  for (std::string x; std::getline(ss, x, ',');)
    v.push_back(std::atoi(x.c_str()));
  return v;
}

void usage() {
  std::fprintf(stderr,
               "usage: gw_server [--port P] [--engine-core C] "
               "[--session-cores C1,C2,...] [--no-risk] [limit flags]\n"
               "  --port P           TCP port on 127.0.0.1 (default 15000)\n"
               "  --engine-core C    pin the matching thread (default none)\n"
               "  --session-cores L  pin session threads, round-robin\n"
               "  --no-risk          skip every pre-trade check (benchmarks)\n"
               "%s",
               gwtool::kLimitFlagsHelp);
}
} // namespace

int main(int argc, char **argv) {
  gw::GatewayConfig cfg = gw::demoConfig();
  gw::RiskLimits limits;
  bool risk = true;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (gwtool::limitFlag(argc, argv, i, limits))
      continue;
    if (!std::strcmp(a, "--port") && i + 1 < argc)
      cfg.port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
    else if (!std::strcmp(a, "--engine-core") && i + 1 < argc)
      cfg.engineCore = std::atoi(argv[++i]);
    else if (!std::strcmp(a, "--session-cores") && i + 1 < argc)
      cfg.sessionCores = parseCores(argv[++i]);
    else if (!std::strcmp(a, "--no-risk"))
      risk = false;
    else {
      usage();
      return 2;
    }
  }
  for (auto &acct : cfg.accounts) {
    acct.limits = limits;
    acct.riskEnabled = risk;
  }

  gw::Gateway gateway(cfg);
  std::string err;
  if (!gateway.start(&err)) {
    std::fprintf(stderr, "gw_server: %s\n", err.c_str());
    return 1;
  }
  gGateway = &gateway;
  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);
  std::signal(SIGUSR1, onSignal);
  std::signal(SIGUSR2, onSignal);

  std::printf("gw_server: SoupBinTCP/OUCH 5.0 on 127.0.0.1:%u session %s\n",
              gateway.port(), cfg.session.c_str());
  std::printf("accounts:");
  for (const auto &a : cfg.accounts)
    std::printf(" %s", a.username.c_str());
  std::printf("  (password \"secret\")\nsymbols:");
  for (const auto &s : cfg.symbols)
    std::printf(" %s@%s", s.name.c_str(), gwtool::price(s.refPrice).c_str());
  std::printf("\nrisk: %s", risk ? "on" : "OFF");
  if (risk)
    std::printf("  max qty %u, max notional $%lld, collar %u bps, position "
                "%lld/symbol %lld total, rate %u/s burst %u",
                limits.maxOrderQty,
                static_cast<long long>(limits.maxNotional / 10'000),
                limits.collarBps, static_cast<long long>(limits.maxSymbolPosition),
                static_cast<long long>(limits.maxTotalPosition),
                limits.ratePerSec, limits.burst);
  std::printf("\nkill switch: kill -USR1 %d (release: -USR2)\n",
              static_cast<int>(getpid()));
  std::fflush(stdout);

  while (!gStop)
    ::pause();
  gateway.stop();

  const auto &st = gateway.stats();
  std::printf("\nconnections %llu, login rejects %llu, protocol errors %llu, "
              "timeouts %llu\n",
              static_cast<unsigned long long>(st.connections.load()),
              static_cast<unsigned long long>(st.loginRejects.load()),
              static_cast<unsigned long long>(st.protocolErrors.load()),
              static_cast<unsigned long long>(st.timeouts.load()));
  for (std::size_t i = 0; i < gateway.accountCount(); ++i) {
    const gw::Account &a = gateway.account(i);
    const gw::AccountStats &s = a.stats();
    std::printf("%-7s entered %llu accepted %llu rejected %llu executed %llu "
                "canceled %llu replaced %llu ignored %llu\n",
                a.config().username.c_str(),
                static_cast<unsigned long long>(s.entered),
                static_cast<unsigned long long>(s.accepted),
                static_cast<unsigned long long>(s.rejected),
                static_cast<unsigned long long>(s.executed),
                static_cast<unsigned long long>(s.canceled),
                static_cast<unsigned long long>(s.replaced),
                static_cast<unsigned long long>(s.ignored));
  }
}
