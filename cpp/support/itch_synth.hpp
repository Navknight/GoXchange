#pragma once

// Deterministic synthetic ITCH 5.0 stream for tests and the synthetic
// benchmark. Not market data: order flow is uniformly random over a set of
// symbols, with prices a few ticks either side of a per-symbol mid so the
// book is never crossed. The generator tracks every live order itself, so the
// final book state is known exactly (Stream::live).
//
// Same Config -> same bytes on every platform: it uses its own xorshift
// generator and plain modulo, not <random> distributions (whose output is
// implementation-defined).

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace itch::synth {

struct Config {
  std::uint32_t symbols = 50; // locates 1..symbols
  std::uint64_t messages = 100'000;
  std::uint64_t seed = 1;
  std::uint32_t targetLive = 0; // live orders to hover around; 0 = 200/symbol
};

struct LiveOrder {
  std::uint64_t ref;
  std::uint16_t locate;
  char side;
  std::uint32_t shares;
  std::uint32_t price;
};

struct Stream {
  std::vector<std::uint8_t> bytes;
  std::vector<LiveOrder> live; // final state, sorted by ref
  std::array<std::uint64_t, 256> byType{};
  std::uint64_t messages = 0;
  std::uint32_t peakLive = 0;
};

// Appends big-endian fields; one call to begin() per message writes the
// 2-byte length prefix and the 11-byte common header.
class Writer {
public:
  explicit Writer(std::vector<std::uint8_t> &out) : out_(out) {}

  void begin(std::size_t len, char type, std::uint16_t locate,
             std::uint64_t timestamp) {
    u16(static_cast<std::uint16_t>(len));
    u8(static_cast<std::uint8_t>(type));
    u16(locate);
    u16(0); // tracking number
    u16(static_cast<std::uint16_t>(timestamp >> 32));
    u32(static_cast<std::uint32_t>(timestamp));
  }
  void u8(std::uint8_t v) { out_.push_back(v); }
  void u16(std::uint16_t v) { u8(v >> 8), u8(v & 0xff); }
  void u32(std::uint32_t v) { u16(v >> 16), u16(v & 0xffff); }
  void u64(std::uint64_t v) { u32(v >> 32), u32(v & 0xffffffff); }
  void chars(const char *s, std::size_t n) { // space padded
    for (std::size_t i = 0; i < n; ++i)
      u8(static_cast<std::uint8_t>(*s ? *s++ : ' '));
  }
  void zeros(std::size_t n) { out_.insert(out_.end(), n, 0); }

private:
  std::vector<std::uint8_t> &out_;
};

class Rng {
public:
  explicit Rng(std::uint64_t seed) : s_(seed * 0x9E3779B97F4A7C15ull + 1) {}
  std::uint64_t next() {
    s_ ^= s_ << 13;
    s_ ^= s_ >> 7;
    s_ ^= s_ << 17;
    return s_;
  }
  std::uint32_t below(std::uint32_t n) {
    return static_cast<std::uint32_t>(next() % n);
  }

private:
  std::uint64_t s_;
};

inline Stream generate(const Config &cfg) {
  Stream st;
  st.bytes.reserve(cfg.messages * 34);
  Writer w(st.bytes);
  Rng rng(cfg.seed);
  const std::uint32_t target =
      cfg.targetLive ? cfg.targetLive : cfg.symbols * 200;

  std::uint64_t ts = 4ull * 3600 * 1'000'000'000; // 04:00:00
  std::uint64_t nextRef = 1000;
  std::uint64_t nextMatch = 1;
  std::vector<std::uint32_t> mid(cfg.symbols + 1);
  std::vector<LiveOrder> live;
  live.reserve(target * 2);

  auto tick = [&] { ts += 1 + rng.below(2000); };
  auto note = [&](char type) {
    ++st.byType[static_cast<std::uint8_t>(type)];
    ++st.messages;
  };
  auto symbol = [](std::uint16_t loc, char *out) {
    std::snprintf(out, 9, "SYM%u", static_cast<unsigned>(loc));
  };
  // Bids sit 1..40 cents under the mid, asks 1..40 cents over it.
  auto priceFor = [&](std::uint16_t loc, char side) {
    const std::uint32_t off = 100 * (1 + rng.below(40));
    return side == 'B' ? mid[loc] - off : mid[loc] + off;
  };
  auto shares = [&] { return 1 + rng.below(rng.below(4) == 0 ? 5000 : 500); };

  // Start of messages, then a directory entry per symbol.
  w.begin(12, 'S', 0, ts), w.u8('O'), note('S');
  for (std::uint16_t loc = 1; loc <= cfg.symbols; ++loc) {
    mid[loc] = 10000 * (10 + rng.below(490)); // $10..$500
    char name[9];
    symbol(loc, name);
    tick();
    w.begin(39, 'R', loc, ts);
    w.chars(name, 8);
    w.u8('Q');                 // market category
    w.u8('N');                 // financial status
    w.u32(100);                // round lot
    w.u8('N');                 // round lots only
    w.u8('C'), w.chars("", 2); // issue classification, subtype
    w.u8('P'), w.u8('N'), w.u8('N'), w.u8('1'), w.u8('N');
    w.u32(0), w.u8('N');
    note('R');
  }

  auto addOrder = [&] {
    const auto loc = static_cast<std::uint16_t>(1 + rng.below(cfg.symbols));
    const char side = rng.below(2) ? 'B' : 'S';
    const LiveOrder o{nextRef, loc, side, shares(), priceFor(loc, side)};
    nextRef += 1 + rng.below(3); // gaps, like real reference numbers
    const bool mpid = rng.below(10) == 0;
    char name[9];
    symbol(loc, name);
    w.begin(mpid ? 40 : 36, mpid ? 'F' : 'A', loc, ts);
    w.u64(o.ref), w.u8(static_cast<std::uint8_t>(side)), w.u32(o.shares);
    w.chars(name, 8), w.u32(o.price);
    if (mpid)
      w.chars("SYNT", 4);
    note(mpid ? 'F' : 'A');
    live.push_back(o);
    st.peakLive = std::max<std::uint32_t>(
        st.peakLive, static_cast<std::uint32_t>(live.size()));
  };
  auto removeAt = [&](std::size_t i) {
    live[i] = live.back();
    live.pop_back();
  };

  while (st.messages + 1 < cfg.messages) {
    tick();
    const std::uint32_t r = rng.below(100);
    const std::uint32_t addPct = live.size() < target ? 55 : 20;
    if (live.empty() || r < addPct) {
      addOrder();
      continue;
    }
    const std::size_t i = rng.below(static_cast<std::uint32_t>(live.size()));
    LiveOrder &o = live[i];
    const std::uint32_t k = rng.below(100);
    if (k < 25) { // execute, sometimes the whole order
      const std::uint32_t n =
          rng.below(3) == 0 ? o.shares : 1 + rng.below(o.shares);
      const bool withPrice = rng.below(5) == 0;
      w.begin(withPrice ? 36 : 31, withPrice ? 'C' : 'E', o.locate, ts);
      w.u64(o.ref), w.u32(n), w.u64(nextMatch++);
      if (withPrice)
        w.u8('Y'), w.u32(o.price + 100); // printed at another price
      note(withPrice ? 'C' : 'E');
      if ((o.shares -= n) == 0)
        removeAt(i);
    } else if (k < 40) { // partial cancel (occasionally all of it)
      const std::uint32_t n =
          rng.below(20) == 0 ? o.shares : 1 + rng.below(o.shares);
      w.begin(23, 'X', o.locate, ts);
      w.u64(o.ref), w.u32(n);
      note('X');
      if ((o.shares -= n) == 0)
        removeAt(i);
    } else if (k < 72) { // delete
      w.begin(19, 'D', o.locate, ts);
      w.u64(o.ref);
      note('D');
      removeAt(i);
    } else if (k < 92) { // replace: new ref, shares and price, same side
      const LiveOrder n{nextRef, o.locate, o.side, shares(),
                        priceFor(o.locate, o.side)};
      nextRef += 1 + rng.below(3);
      w.begin(35, 'U', o.locate, ts);
      w.u64(o.ref), w.u64(n.ref), w.u32(n.shares), w.u32(n.price);
      note('U');
      o = n;
    } else if (k < 97) { // hidden-order trade: no book change
      char name[9];
      symbol(o.locate, name);
      w.begin(44, 'P', o.locate, ts);
      w.u64(0), w.u8(static_cast<std::uint8_t>(o.side)), w.u32(100);
      w.chars(name, 8), w.u32(o.price), w.u64(nextMatch++);
      note('P');
    } else { // types the book ignores, with their real lengths
      static constexpr std::pair<char, std::size_t> kOther[] = {
          {'H', 25}, {'Y', 20}, {'I', 50}, {'L', 26}};
      const auto [type, len] = kOther[rng.below(4)];
      w.begin(len, type, o.locate, ts);
      w.zeros(len - 11);
      note(type);
    }
  }
  tick();
  w.begin(12, 'S', 0, ts), w.u8('C'), note('S'); // end of messages

  std::sort(
      live.begin(), live.end(),
      [](const LiveOrder &a, const LiveOrder &b) { return a.ref < b.ref; });
  st.live = std::move(live);
  return st;
}

}
