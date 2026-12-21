#pragma once

// Risk-limit flags shared by gw_server and gw_dash, so the dashboard shows
// the same limits the gateway enforces when both get the same flags.

#include "gw/risk.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace gwtool {

inline const char *kLimitFlagsHelp =
    "  --max-qty N        max shares per order (default 5000)\n"
    "  --max-notional D   max dollars per order (default 500000)\n"
    "  --collar-bps N     price collar around the reference (default 500)\n"
    "  --max-pos N        per-symbol position limit, shares (default 10000)\n"
    "  --max-total N      total position limit, shares (default 25000)\n"
    "  --rate N           orders per second, token refill (default 50)\n"
    "  --burst N          token bucket size (default 20)\n";

// Consumes argv[i] (and its value) if it is a limit flag.
inline bool limitFlag(int argc, char **argv, int &i, gw::RiskLimits &l) {
  const char *f = argv[i];
  if (i + 1 >= argc)
    return false;
  const long long v = std::atoll(argv[i + 1]);
  if (!std::strcmp(f, "--max-qty"))
    l.maxOrderQty = static_cast<std::uint32_t>(v);
  else if (!std::strcmp(f, "--max-notional"))
    l.maxNotional = v * 10'000;
  else if (!std::strcmp(f, "--collar-bps"))
    l.collarBps = static_cast<std::uint32_t>(v);
  else if (!std::strcmp(f, "--max-pos"))
    l.maxSymbolPosition = v;
  else if (!std::strcmp(f, "--max-total"))
    l.maxTotalPosition = v;
  else if (!std::strcmp(f, "--rate"))
    l.ratePerSec = static_cast<std::uint32_t>(v);
  else if (!std::strcmp(f, "--burst"))
    l.burst = static_cast<std::uint32_t>(v);
  else
    return false;
  ++i;
  return true;
}

inline std::string price(std::uint64_t p) {
  char b[32];
  std::snprintf(b, sizeof b, "%llu.%02llu",
                static_cast<unsigned long long>(p / 10'000),
                static_cast<unsigned long long>(p % 10'000 / 100));
  return b;
}

}
