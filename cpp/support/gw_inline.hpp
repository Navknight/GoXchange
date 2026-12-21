#pragma once

// The gateway's account logic and matcher wired together on one thread, no
// sockets and no queues: what a session thread and the engine thread do for
// one order, in one call stack. Used by the tests and by the in-process
// latency benchmark.

#include "gw/exchange.hpp"
#include "gw/ouch.hpp"
#include "gw/session.hpp"

#include <memory>
#include <vector>

namespace gw {

struct Inline {
  struct Sink {
    Inline *h;
    void operator()(std::uint16_t a, const Event &e) const {
      h->accounts[a]->onEvent(e, h->now);
    }
  };
  struct Send {
    Inline *h;
    void operator()(const Command &c) const { h->matcher->process(c); }
  };

  explicit Inline(std::vector<SymbolConfig> syms,
                  std::vector<Account::Config> accts,
                  std::uint32_t maxOrdersPerBook = 1u << 16)
      : symbols(std::move(syms)) {
    // Sink and Send hold `this`.
    std::uint32_t maxOrders = 1;
    for (std::size_t i = 0; i < accts.size(); ++i) {
      accts[i].id = static_cast<std::uint16_t>(i);
      accounts.push_back(std::make_unique<Account>(accts[i], symbols, now));
      read.push_back(1);
      maxOrders = std::max(maxOrders, accts[i].maxOrders);
    }
    matcher = std::make_unique<Matcher<Sink>>(symbols.size(), maxOrdersPerBook,
                                              accounts.size(), maxOrders,
                                              Sink{this});
  }

  Inline(const Inline &) = delete;
  Inline &operator=(const Inline &) = delete;

  // Delivers one OUCH message from account `a`'s client.
  ouch::Decode message(std::uint16_t a, const std::uint8_t *m, std::size_t n) {
    Send s{this};
    return accounts[a]->onMessage(m, n, now, s);
  }

  ouch::Decode enter(std::uint16_t a, std::uint32_t ref, char side,
                     std::uint32_t qty, std::string_view sym,
                     std::uint64_t price, char tif = ouch::tif::Day) {
    std::uint8_t b[64];
    return message(a, b,
                   ouch::encodeEnterOrder(b, {ref, side, qty, sym, price, tif}));
  }
  ouch::Decode cancel(std::uint16_t a, std::uint32_t ref, std::uint32_t size = 0) {
    std::uint8_t b[16];
    return message(a, b, ouch::encodeCancelOrder(b, ref, size));
  }
  ouch::Decode replace(std::uint16_t a, std::uint32_t orig, std::uint32_t ref,
                       std::uint32_t qty, std::uint64_t price) {
    std::uint8_t b[64];
    return message(a, b, ouch::encodeReplaceOrder(b, orig, ref, qty, price));
  }
  ouch::Decode toggle(std::uint16_t a, char type, std::uint32_t ref) {
    std::uint8_t b[16];
    return message(a, b, ouch::encodeToggle(b, type, ref));
  }

  // Responses journaled for account `a` since the last call.
  std::vector<ouch::Response> responses(std::uint16_t a) {
    std::vector<ouch::Response> out;
    Journal &j = accounts[a]->journal();
    for (; read[a] < j.nextSeq(); ++read[a]) {
      std::size_t n;
      const std::uint8_t *m = j.at(read[a], n);
      ouch::Response r;
      if (ouch::decodeOutbound(m, n, r))
        out.push_back(r);
    }
    return out;
  }

  std::vector<SymbolConfig> symbols;
  std::vector<std::unique_ptr<Account>> accounts;
  std::unique_ptr<Matcher<Sink>> matcher;
  std::vector<std::uint64_t> read; // next journal sequence to read
  std::uint64_t now = 1'000'000'000;
};

}
