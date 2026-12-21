// gw_dash: a terminal dashboard that connects to gw_server as the TRADER
// account and shows, live, the orders it sends, what the gateway answers
// (accepted, executed, canceled, rejected with the reason), its position
// against the limits, and the kill switch. A second connection, the MAKER
// account, posts offers for the trader to buy from.
//
//   gw_dash               interactive: keys below
//   gw_dash --demo        scripted scenario: normal flow, fat finger, rate
//                         burst, position limit, kill switch
//   gw_dash --demo --plain  the same scenario as a plain text log
//
// ANSI escape codes only; no curses, no other dependency.

#include "gw/client.hpp"
#include "gw/risk.hpp"
#include "gw/server.hpp" // demoConfig
#include "gw_flags.hpp"

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <poll.h>
#include <termios.h>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;

struct Order {
  int symbol;
  char side;
  std::uint32_t qty;
  std::uint64_t price;
  std::uint32_t open = 0;
  bool live = false;
};

class Dashboard {
public:
  Dashboard(gw::GatewayConfig cfg, gw::RiskLimits limits, bool plain)
      : cfg_(std::move(cfg)), limits_(limits), plain_(plain),
        pos_(cfg_.symbols.size()), start_(Clock::now()) {}

  bool connect(std::uint16_t port) {
    if (!trader_.connect("127.0.0.1", port, "TRADER", "secret", 0) ||
        !maker_.connect("127.0.0.1", port, "MAKER", "secret", 0)) {
      std::fprintf(stderr,
                   "gw_dash: cannot log in on port %u (is gw_server running, "
                   "and no other TRADER/MAKER session connected?)\n",
                   port);
      return false;
    }
    return true;
  }

  // ---- actions ---------------------------------------------------------------
  void enter(char side, std::uint32_t qty, int sym, std::uint64_t price,
             char tif = gw::ouch::tif::Day) {
    const std::uint32_t ref = nextRef_++;
    std::uint8_t b[64];
    trader_.send(b, gw::ouch::encodeEnterOrder(
                        b, {ref, side, qty, cfg_.symbols[sym].name, price, tif}));
    orders_[ref] = {sym, side, qty, price};
    ++sent_;
    log("TRADER -> enter #%u %s %u %s @ %s%s", ref, side == 'B' ? "BUY" : "SELL",
        qty, cfg_.symbols[sym].name.c_str(), gwtool::price(price).c_str(),
        tif == gw::ouch::tif::Ioc ? " IOC" : "");
  }

  void replace(std::uint32_t orig, std::uint32_t qty, std::uint64_t price) {
    const std::uint32_t ref = nextRef_++;
    std::uint8_t b[64];
    trader_.send(b, gw::ouch::encodeReplaceOrder(b, orig, ref, qty, price));
    if (auto it = orders_.find(orig); it != orders_.end())
      orders_[ref] = {it->second.symbol, it->second.side, qty, price};
    ++sent_;
    log("TRADER -> replace #%u with #%u %u @ %s", orig, ref, qty,
        gwtool::price(price).c_str());
  }

  void toggle(char type) {
    std::uint8_t b[16];
    trader_.send(b, gw::ouch::encodeToggle(b, type, nextRef_++));
    log("TRADER -> %s", type == 'D' ? "KILL SWITCH (disable order entry)"
                                    : "enable order entry");
  }

  void cancelAll() {
    for (auto &[ref, o] : orders_)
      if (o.live) {
        std::uint8_t b[16];
        trader_.send(b, gw::ouch::encodeCancelOrder(b, ref, 0));
        log("TRADER -> cancel #%u", ref);
      }
  }

  // The maker offers `lots` x `qty` shares at `price` above the reference.
  void makerOffers(int sym, int lots, std::uint32_t qty, std::uint64_t price) {
    for (int i = 0; i < lots; ++i) {
      std::uint8_t b[64];
      maker_.send(b, gw::ouch::encodeEnterOrder(
                         b, {makerRef_++, 'S', qty, cfg_.symbols[sym].name, price}));
    }
    log("MAKER  -> offers %d x %u %s @ %s", lots, qty,
        cfg_.symbols[sym].name.c_str(), gwtool::price(price).c_str());
  }

  // Reads responses until nothing arrives for `quietMs`.
  void drain(int quietMs = 40) {
    for (bool any = true; any;) {
      any = false;
      gw::ouch::Response r;
      while (maker_.next(r, 0))
        onMaker(r), any = true;
      if (trader_.next(r, quietMs))
        onTrader(r), any = true;
    }
    if (!plain_)
      render();
  }

  void heading(const char *title) {
    log("");
    log("== %s", title);
    if (plain_)
      return;
    render();
  }

  // ---- display -------------------------------------------------------------
  void render() {
    std::string s = "\x1b[H\x1b[2J";
    char line[256];
    auto add = [&](const char *fmt, ...) {
      va_list ap;
      va_start(ap, fmt);
      std::vsnprintf(line, sizeof line, fmt, ap);
      va_end(ap);
      s += line;
      s += "\x1b[K\n";
    };
    add("\x1b[1mGoXchange order-entry gateway\x1b[0m   TRADER @ session %s   "
        "order entry: %s",
        trader_.session().c_str(),
        killed_ ? "\x1b[41;97m KILLED \x1b[0m" : "\x1b[42;30m ENABLED \x1b[0m");
    add("");
    add("sent %-6llu accepted %-6llu rejected %-6llu fills %-6llu (%llu sh) "
        "canceled %llu",
        sent_, accepted_, rejected_, fills_, filledShares_, canceled_);
    add("");
    add("\x1b[1m%-6s %9s %9s %9s %9s  %-24s\x1b[0m", "symbol", "position",
        "open buy", "open sell", "limit", "worst case vs limit");
    std::int64_t total = 0;
    for (std::size_t i = 0; i < pos_.size(); ++i) {
      std::int64_t ob = 0, os = 0;
      for (auto &[ref, o] : orders_)
        if (o.live && o.symbol == static_cast<int>(i))
          (o.side == 'B' ? ob : os) += o.open;
      const std::int64_t worst =
          std::max(std::llabs(pos_[i] + ob), std::llabs(pos_[i] - os));
      total += worst;
      add("%-6s %9lld %9lld %9lld %9lld  %s", cfg_.symbols[i].name.c_str(),
          static_cast<long long>(pos_[i]), static_cast<long long>(ob),
          static_cast<long long>(os),
          static_cast<long long>(limits_.maxSymbolPosition),
          bar(worst, limits_.maxSymbolPosition).c_str());
    }
    add("%-6s %39lld  %s", "total", static_cast<long long>(limits_.maxTotalPosition),
        bar(total, limits_.maxTotalPosition).c_str());
    add("");
    add("limits: max qty %u, max notional $%lld, collar %u bps, rate %u/s "
        "burst %u",
        limits_.maxOrderQty, static_cast<long long>(limits_.maxNotional / 10'000),
        limits_.collarBps, limits_.ratePerSec, limits_.burst);
    std::string why;
    for (auto &[code, n] : rejects_)
      why += "  " + std::string(gw::rejectName(code)) + ": " + std::to_string(n);
    add("rejects:%s", why.empty() ? "  none" : why.c_str());
    add("");
    for (const std::string &l : log_)
      add("%s", l.c_str());
    if (!demo_)
      add("\n\x1b[2m[b]uy [s]ell (marketable)  [p]ost bid  [f]at finger  "
          "[r]ate burst  [1-3] symbol (%s)  [c]ancel all  [k]ill  [e]nable  "
          "[m]ore liquidity  [q]uit\x1b[0m",
          cfg_.symbols[sym_].name.c_str());
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fflush(stdout);
  }

  void summary() {
    std::printf("\nfinal: sent %llu, accepted %llu, rejected %llu, fills %llu "
                "(%llu shares), canceled %llu\n",
                sent_, accepted_, rejected_, fills_, filledShares_, canceled_);
    for (std::size_t i = 0; i < pos_.size(); ++i)
      std::printf("  %-5s position %6lld / limit %lld\n",
                  cfg_.symbols[i].name.c_str(), static_cast<long long>(pos_[i]),
                  static_cast<long long>(limits_.maxSymbolPosition));
    std::printf("rejects by reason:\n");
    for (auto &[code, n] : rejects_)
      std::printf("  0x%04X %-28s %llu\n", code, gw::rejectName(code), n);
  }

  void setRefBase(std::uint32_t base) { nextRef_ = makerRef_ = base; }
  int sym_ = 0;
  bool demo_ = false;
  const gw::GatewayConfig &config() const { return cfg_; }
  std::uint32_t lastRef() const { return nextRef_ - 1; }
  std::uint64_t ref(int s) const { return cfg_.symbols[s].refPrice; }
  std::int64_t position(int s) const { return pos_[s]; }

private:
  std::string bar(std::int64_t v, std::int64_t limit) const {
    const int width = 20;
    const int n = limit > 0 ? static_cast<int>(std::min<std::int64_t>(
                                  width, v * width / limit))
                            : 0;
    const char *color = v * 10 >= limit * 9 ? "\x1b[31m" : v * 2 >= limit ? "\x1b[33m"
                                                                          : "\x1b[32m";
    std::string b = color;
    for (int i = 0; i < width; ++i)
      b += i < n ? "#" : ".";
    char pct[32];
    std::snprintf(pct, sizeof pct, "\x1b[0m %3lld%%",
                  static_cast<long long>(limit ? v * 100 / limit : 0));
    return b + pct;
  }

  void log(const char *fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    const double t =
        std::chrono::duration<double>(Clock::now() - start_).count();
    char stamped[240];
    if (line[0])
      std::snprintf(stamped, sizeof stamped, "[%7.3f] %s", t, line);
    else
      stamped[0] = 0;
    if (plain_) {
      std::printf("%s\n", stamped);
      return;
    }
    log_.push_back(stamped);
    while (log_.size() > 18)
      log_.pop_front();
  }

  void onMaker(const gw::ouch::Response &r) {
    if (r.type == 'E')
      log("MAKER  <- executed %u @ %s", r.quantity, gwtool::price(r.price).c_str());
    else if (r.type == 'J')
      log("MAKER  <- rejected: %s", gw::rejectName(r.rejectCode));
  }

  void onTrader(const gw::ouch::Response &r) {
    auto it = orders_.find(r.userRef);
    Order *o = it == orders_.end() ? nullptr : &it->second;
    switch (r.type) {
    case 'A':
      ++accepted_;
      if (o)
        o->live = true, o->open = r.quantity;
      log("TRADER <- accepted #%u (order ref %llu)", r.userRef,
          static_cast<unsigned long long>(r.orderRef));
      break;
    case 'U': {
      ++accepted_;
      auto old = orders_.find(r.origUserRef);
      if (old != orders_.end())
        old->second.live = false;
      if (o)
        o->live = true, o->open = r.quantity;
      log("TRADER <- replaced #%u by #%u, %u open @ %s", r.origUserRef,
          r.userRef, r.quantity, gwtool::price(r.price).c_str());
      break;
    }
    case 'E':
      ++fills_;
      filledShares_ += r.quantity;
      if (o) {
        pos_[o->symbol] += o->side == 'B' ? r.quantity : -std::int64_t(r.quantity);
        o->open -= r.quantity;
        o->live = o->open > 0;
      }
      log("TRADER <- executed #%u %u @ %s (%s liquidity)", r.userRef,
          r.quantity, gwtool::price(r.price).c_str(),
          r.liquidity == 'A' ? "added" : "removed");
      break;
    case 'C':
      ++canceled_;
      if (o) {
        o->open -= std::min(o->open, r.quantity);
        o->live = o->open > 0;
      }
      log("TRADER <- canceled #%u %u shares (reason %c)", r.userRef, r.quantity,
          r.reason);
      break;
    case 'J':
      ++rejected_;
      ++rejects_[r.rejectCode];
      log("TRADER <- \x1b[31mREJECTED\x1b[0m #%u: %s (0x%04X)", r.userRef,
          gw::rejectName(r.rejectCode), r.rejectCode);
      break;
    case 'G':
      killed_ = true;
      log("TRADER <- order entry disabled: kill switch on");
      break;
    case 'K':
      killed_ = false;
      log("TRADER <- order entry enabled");
      break;
    default:
      break;
    }
  }

  gw::GatewayConfig cfg_;
  gw::RiskLimits limits_;
  bool plain_;
  gw::Client trader_, maker_;
  std::map<std::uint32_t, Order> orders_;
  std::vector<std::int64_t> pos_;
  std::map<std::uint16_t, unsigned long long> rejects_;
  std::deque<std::string> log_;
  unsigned long long sent_ = 0, accepted_ = 0, rejected_ = 0, fills_ = 0,
                     filledShares_ = 0, canceled_ = 0;
  bool killed_ = false;
  std::uint32_t nextRef_ = 1, makerRef_ = 1;
  Clock::time_point start_;
};

// A new session starts its UserRefNums at 1, but a gateway that has already
// seen this account remembers the last one: start above what it has seen.
// (The client logs in asking only for new messages, so it cannot read them.)
std::uint32_t refBase() {
  return static_cast<std::uint32_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count() %
      1'000'000'000ull);
}

// Shows the answers as they arrive, then waits so a viewer can follow.
void pause(Dashboard &d, int ms) {
  d.drain();
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void runDemo(Dashboard &d, int stepMs) {
  constexpr std::uint64_t tick = 500; // 5 cents
  const std::uint64_t ref = d.ref(0);
  d.heading("1. liquidity: the maker offers 10,000 AAPL at the reference + 5c");
  d.makerOffers(0, 4, 2'500, ref + tick);
  pause(d, stepMs);

  d.heading("2. normal flow: buy, rest a bid, move it with a replace");
  d.enter('B', 500, 0, ref + tick);
  pause(d, stepMs);
  d.enter('B', 1'000, 0, ref + 2 * tick); // trades at the maker's price
  pause(d, stepMs);
  d.enter('B', 300, 0, ref - 10 * tick);
  pause(d, stepMs);
  d.replace(d.lastRef(), 300, ref - 8 * tick);
  pause(d, stepMs);

  d.heading("3. fat fingers: price, size and notional limits");
  d.enter('B', 100, 0, ref * 13 / 10); // 30% through the reference
  pause(d, stepMs);
  d.enter('B', 8'000, 0, ref + tick); // over the max order size
  pause(d, stepMs);
  d.enter('B', 2'700, 0, ref + tick); // $513k: over the max notional
  pause(d, stepMs);

  d.heading("4. rate burst: 30 orders at once against a bucket of 20");
  std::this_thread::sleep_for(std::chrono::milliseconds(500)); // refill
  for (int i = 0; i < 30; ++i)
    d.enter('B', 10, 1, d.ref(1) - (20 + i) * tick);
  pause(d, stepMs);

  d.heading("5. position limit: keep buying AAPL until the gateway says no");
  for (int i = 0; i < 4; ++i) {
    d.enter('B', 2'500, 0, ref + tick);
    pause(d, stepMs);
  }

  d.heading("6. kill switch: cancel everything, block new orders, re-enable");
  d.toggle('D');
  pause(d, stepMs);
  d.enter('B', 100, 0, ref);
  pause(d, stepMs);
  d.toggle('E');
  pause(d, stepMs);
  d.enter('S', 100, 0, ref - tick);
  pause(d, stepMs);
}

void runInteractive(Dashboard &d) {
  termios old{};
  tcgetattr(STDIN_FILENO, &old);
  termios raw = old;
  raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
  tcsetattr(STDIN_FILENO, TCSANOW, &raw);
  std::printf("\x1b[?25l");
  d.makerOffers(0, 2, 2'500, d.ref(0) + 500);
  d.drain();
  for (;;) {
    pollfd p{STDIN_FILENO, POLLIN, 0};
    if (::poll(&p, 1, 100) <= 0) {
      d.drain(5);
      continue;
    }
    char k = 0;
    if (::read(STDIN_FILENO, &k, 1) != 1 || k == 'q')
      break;
    const int s = d.sym_;
    const std::uint64_t ref = d.ref(s);
    switch (k) {
    case 'b': d.enter('B', 100, s, ref + 500); break;
    case 's': d.enter('S', 100, s, ref - 500); break;
    case 'p': d.enter('B', 100, s, ref - 5'000); break;
    case 'f': d.enter('B', 100, s, ref * 13 / 10); break;
    case 'r':
      for (int i = 0; i < 30; ++i)
        d.enter('B', 10, s, ref - 10'000 - i * 100);
      break;
    case 'c': d.cancelAll(); break;
    case 'k': d.toggle('D'); break;
    case 'e': d.toggle('E'); break;
    case 'm': d.makerOffers(s, 2, 2'500, ref + 500); break;
    case '1': case '2': case '3':
      if (static_cast<std::size_t>(k - '1') < d.config().symbols.size())
        d.sym_ = k - '1';
      break;
    default: break;
    }
    d.drain(5);
  }
  tcsetattr(STDIN_FILENO, TCSANOW, &old);
  std::printf("\x1b[?25h\n");
}
} // namespace

int main(int argc, char **argv) {
  std::uint16_t port = 15000;
  bool demo = false, plain = false;
  int stepMs = 400;
  gw::RiskLimits limits;
  for (int i = 1; i < argc; ++i) {
    if (gwtool::limitFlag(argc, argv, i, limits))
      continue;
    if (!std::strcmp(argv[i], "--port") && i + 1 < argc)
      port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--demo"))
      demo = true;
    else if (!std::strcmp(argv[i], "--plain"))
      plain = true;
    else if (!std::strcmp(argv[i], "--step-ms") && i + 1 < argc)
      stepMs = std::atoi(argv[++i]);
    else {
      std::fprintf(stderr,
                   "usage: gw_dash [--port P] [--demo [--plain] [--step-ms N]] "
                   "[limit flags as given to gw_server]\n%s",
                   gwtool::kLimitFlagsHelp);
      return 2;
    }
  }
  Dashboard d(gw::demoConfig(), limits, plain && demo);
  d.demo_ = demo;
  if (!d.connect(port))
    return 1;
  d.setRefBase(refBase());
  if (demo) {
    runDemo(d, stepMs);
    d.drain(200);
    if (plain)
      d.summary();
  } else {
    runInteractive(d);
    d.summary();
  }
}
