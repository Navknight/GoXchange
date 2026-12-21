#pragma once

// NASDAQ OUCH 5.0 order entry messages (North American spec, Oct 2025).
//
// OUCH messages ride inside SoupBinTCP packets: client orders in Unsequenced
// Data packets, exchange responses in Sequenced Data packets. Each message
// starts with a fixed part at fixed offsets, then a 2-byte appendage length
// and that many bytes of optional TagValue fields ([length][tag][value]).
// Integers are big-endian and unsigned. Prices are 8 bytes with 4 implied
// decimals ($1 = 10000). Alpha fields are space-padded on the right.
//
// Like the ITCH decoder: the message is bounds-checked once, then every field
// is a fixed-offset load straight from the receive buffer. No allocation, no
// virtual calls; the handler is a template parameter.
//
// Supported here: inbound O Enter Order, U Replace, X Cancel, D Disable Order
// Entry, E Enable Order Entry, Q Account Query; outbound S System Event,
// A Accepted, U Replaced, C Canceled, E Executed, J Rejected, G and K (the
// Disable and Enable responses), Q Account Query Response. Optional appendage fields are checked for structure and
// otherwise ignored.

#include "gw/wire.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace gw::ouch {

// Fixed part of each message, appendage length field included where the
// spec makes it mandatory.
namespace len {
inline constexpr std::size_t EnterOrder = 47;
inline constexpr std::size_t ReplaceOrder = 40;
inline constexpr std::size_t CancelOrder = 9;     // appendage optional
inline constexpr std::size_t OrderEntryToggle = 11; // D and E
inline constexpr std::size_t SystemEvent = 10;
inline constexpr std::size_t Accepted = 64;
inline constexpr std::size_t Replaced = 68;
inline constexpr std::size_t Canceled = 18; // appendage optional, omitted
inline constexpr std::size_t Executed = 36;
inline constexpr std::size_t Rejected = 29; // appendage optional, omitted
inline constexpr std::size_t ToggleResponse = 19; // G and K
inline constexpr std::size_t AccountQuery = 1;      // appendage optional
inline constexpr std::size_t QueryResponse = 13;    // appendage optional, omitted
inline constexpr std::size_t MaxInbound = 1024;   // fixed part + appendage
inline constexpr std::size_t MaxOutbound = Replaced;
} // namespace len

// Largest price the spec accepts ($199,999.9900); 0x7FFFFFFF and $200,000
// flag a market order for a cross.
inline constexpr std::uint64_t kMaxPrice = 1'999'999'900;
inline constexpr std::uint64_t kMarketPrice = 0x7FFFFFFF;
inline constexpr std::uint64_t kMarketPriceAlt = 2'000'000'000;
inline constexpr std::uint32_t kMaxShares = 999'999; // "less than 1,000,000"

namespace tif {
inline constexpr char Day = '0';
inline constexpr char Ioc = '3';
} // namespace tif

// Appendix B cancel reasons used here.
namespace cancel {
inline constexpr char Ioc = 'I';
inline constexpr char SelfMatch = 'Q';
inline constexpr char Supervisory = 'S';
inline constexpr char User = 'U';
} // namespace cancel

struct EnterOrder {
  std::uint32_t userRef;
  char side; // B, S, T (short), E (short exempt)
  std::uint32_t quantity;
  const char *symbol; // 8 bytes, in the buffer
  std::uint64_t price;
  char tif;
  char display;
  char capacity;
  char iso;
  char crossType;
  const char *clOrdId; // 14 bytes, in the buffer
};

struct ReplaceOrder {
  std::uint32_t origUserRef;
  std::uint32_t userRef;
  std::uint32_t quantity; // total liable, previous executions included
  std::uint64_t price;
  char tif;
  char display;
  char iso;
  const char *clOrdId;
};

struct CancelOrder {
  std::uint32_t userRef;
  std::uint32_t quantity; // new intended order size; 0 cancels everything
};

struct OrderEntryToggle { // 'D' disable, 'E' enable
  char type;
  std::uint32_t userRef;
  const char *firm; // 4 bytes
};

enum class Decode : std::uint8_t {
  Ok,
  Empty,        // zero-length message
  Unknown,      // a type this gateway does not handle (passed to onOther)
  Truncated,    // shorter than the fixed part of its type
  BadAppendage, // appendage length or a TagValue does not fit the message
};

inline const char *describe(Decode d) noexcept {
  switch (d) {
  case Decode::Ok:
    return "ok";
  case Decode::Empty:
    return "empty message";
  case Decode::Unknown:
    return "unsupported message type";
  case Decode::Truncated:
    return "message shorter than its fixed part";
  case Decode::BadAppendage:
    return "appendage length does not match the message";
  }
  return "?";
}

namespace detail {
inline const char *chars(const std::uint8_t *p) noexcept {
  return reinterpret_cast<const char *>(p);
}

// The appendage length at `at` must cover exactly the rest of the message,
// and the TagValue elements inside must tile it.
inline Decode appendage(const std::uint8_t *m, std::size_t n,
                        std::size_t at) noexcept {
  if (n < at + 2)
    return Decode::Truncated;
  const std::size_t total = be16(m + at);
  if (at + 2 + total != n)
    return Decode::BadAppendage;
  for (std::size_t i = at + 2; i < n;) {
    const std::size_t element = m[i]; // bytes after this length byte
    if (element == 0 || i + 1 + element > n)
      return Decode::BadAppendage;
    i += 1 + element;
  }
  return Decode::Ok;
}
} // namespace detail

// Decodes one client message. The handler implements onEnter, onReplace,
// onCancel, onToggle and onQuery; Unknown types are reported, not passed on.
template <typename H>
Decode decodeInbound(const std::uint8_t *m, std::size_t n, H &h) {
  using detail::appendage;
  using detail::chars;
  if (n == 0)
    return Decode::Empty;
  switch (static_cast<char>(m[0])) {
  case 'O': {
    if (const Decode d = appendage(m, n, 45); d != Decode::Ok)
      return d;
    h.onEnter(EnterOrder{be32(m + 1), static_cast<char>(m[5]), be32(m + 6),
                         chars(m + 10), be64(m + 18), static_cast<char>(m[26]),
                         static_cast<char>(m[27]), static_cast<char>(m[28]),
                         static_cast<char>(m[29]), static_cast<char>(m[30]),
                         chars(m + 31)});
    return Decode::Ok;
  }
  case 'U': {
    if (const Decode d = appendage(m, n, 38); d != Decode::Ok)
      return d;
    h.onReplace(ReplaceOrder{be32(m + 1), be32(m + 5), be32(m + 9),
                             be64(m + 13), static_cast<char>(m[21]),
                             static_cast<char>(m[22]),
                             static_cast<char>(m[23]), chars(m + 24)});
    return Decode::Ok;
  }
  case 'X': {
    if (n < len::CancelOrder)
      return Decode::Truncated;
    if (n > len::CancelOrder) // the appendage is optional on Cancel
      if (const Decode d = appendage(m, n, 9); d != Decode::Ok)
        return d;
    h.onCancel(CancelOrder{be32(m + 1), be32(m + 5)});
    return Decode::Ok;
  }
  case 'D':
  case 'E': {
    if (const Decode d = appendage(m, n, 9); d != Decode::Ok)
      return d;
    h.onToggle(
        OrderEntryToggle{static_cast<char>(m[0]), be32(m + 1), chars(m + 5)});
    return Decode::Ok;
  }
  case 'Q':
    if (n > len::AccountQuery)
      if (const Decode d = appendage(m, n, 1); d != Decode::Ok)
        return d;
    h.onQuery();
    return Decode::Ok;
  default:
    return Decode::Unknown;
  }
}

// ---- outbound (server side encode) ----------------------------------------
// Each encoder writes the whole message and returns its length. `ts` is
// nanoseconds since midnight.

inline std::size_t encodeSystemEvent(std::uint8_t *o, std::uint64_t ts,
                                     char event) noexcept {
  o[0] = 'S';
  put64(o + 1, ts);
  o[9] = static_cast<std::uint8_t>(event);
  return len::SystemEvent;
}

struct Accepted {
  std::uint64_t ts;
  std::uint32_t userRef;
  char side;
  std::uint32_t quantity;
  std::uint64_t symbol; // symbolKey
  std::uint64_t price;
  char tif;
  char display;
  std::uint64_t orderRef;
  char capacity;
  char iso;
  char crossType;
  char state; // L live, D dead
  const char *clOrdId;
};

inline std::size_t encodeAccepted(std::uint8_t *o, const Accepted &a) noexcept {
  o[0] = 'A';
  put64(o + 1, a.ts);
  put32(o + 9, a.userRef);
  o[13] = static_cast<std::uint8_t>(a.side);
  put32(o + 14, a.quantity);
  std::memcpy(o + 18, &a.symbol, 8);
  put64(o + 26, a.price);
  o[34] = static_cast<std::uint8_t>(a.tif);
  o[35] = static_cast<std::uint8_t>(a.display);
  put64(o + 36, a.orderRef);
  o[44] = static_cast<std::uint8_t>(a.capacity);
  o[45] = static_cast<std::uint8_t>(a.iso);
  o[46] = static_cast<std::uint8_t>(a.crossType);
  o[47] = static_cast<std::uint8_t>(a.state);
  std::memcpy(o + 48, a.clOrdId, 14);
  put16(o + 62, 0);
  return len::Accepted;
}

struct Replaced {
  std::uint64_t ts;
  std::uint32_t origUserRef;
  std::uint32_t userRef;
  char side;
  std::uint32_t quantity; // shares outstanding after the replace
  std::uint64_t symbol;
  std::uint64_t price;
  char tif;
  char display;
  std::uint64_t orderRef;
  char capacity;
  char iso;
  char crossType;
  char state;
  const char *clOrdId;
};

inline std::size_t encodeReplaced(std::uint8_t *o, const Replaced &r) noexcept {
  o[0] = 'U';
  put64(o + 1, r.ts);
  put32(o + 9, r.origUserRef);
  put32(o + 13, r.userRef);
  o[17] = static_cast<std::uint8_t>(r.side);
  put32(o + 18, r.quantity);
  std::memcpy(o + 22, &r.symbol, 8);
  put64(o + 30, r.price);
  o[38] = static_cast<std::uint8_t>(r.tif);
  o[39] = static_cast<std::uint8_t>(r.display);
  put64(o + 40, r.orderRef);
  o[48] = static_cast<std::uint8_t>(r.capacity);
  o[49] = static_cast<std::uint8_t>(r.iso);
  o[50] = static_cast<std::uint8_t>(r.crossType);
  o[51] = static_cast<std::uint8_t>(r.state);
  std::memcpy(o + 52, r.clOrdId, 14);
  put16(o + 66, 0);
  return len::Replaced;
}

inline std::size_t encodeCanceled(std::uint8_t *o, std::uint64_t ts,
                                  std::uint32_t userRef,
                                  std::uint32_t decrement,
                                  char reason) noexcept {
  o[0] = 'C';
  put64(o + 1, ts);
  put32(o + 9, userRef);
  put32(o + 13, decrement); // incremental, not cumulative
  o[17] = static_cast<std::uint8_t>(reason);
  return len::Canceled;
}

inline std::size_t encodeExecuted(std::uint8_t *o, std::uint64_t ts,
                                  std::uint32_t userRef, std::uint32_t quantity,
                                  std::uint64_t price, char liquidity,
                                  std::uint64_t match) noexcept {
  o[0] = 'E';
  put64(o + 1, ts);
  put32(o + 9, userRef);
  put32(o + 13, quantity);
  put64(o + 17, price);
  o[25] = static_cast<std::uint8_t>(liquidity);
  put64(o + 26, match);
  put16(o + 34, 0);
  return len::Executed;
}

inline std::size_t encodeRejected(std::uint8_t *o, std::uint64_t ts,
                                  std::uint32_t userRef, std::uint16_t reason,
                                  const char *clOrdId) noexcept {
  o[0] = 'J';
  put64(o + 1, ts);
  put32(o + 9, userRef);
  put16(o + 13, reason);
  std::memcpy(o + 15, clOrdId, 14);
  return len::Rejected;
}

inline std::size_t encodeToggleResponse(std::uint8_t *o, char type,
                                        std::uint64_t ts, std::uint32_t userRef,
                                        const char *firm) noexcept {
  o[0] = static_cast<std::uint8_t>(type); // 'G' or 'K'
  put64(o + 1, ts);
  put32(o + 9, userRef);
  std::memcpy(o + 13, firm, 4);
  put16(o + 17, 0);
  return len::ToggleResponse;
}

inline std::size_t encodeQueryResponse(std::uint8_t *o, std::uint64_t ts,
                                       std::uint32_t nextUserRef) noexcept {
  o[0] = 'Q';
  put64(o + 1, ts);
  put32(o + 9, nextUserRef);
  return len::QueryResponse;
}

// ---- client side: encode requests, decode responses ------------------------

struct NewOrder {
  std::uint32_t userRef;
  char side;
  std::uint32_t quantity;
  std::string_view symbol;
  std::uint64_t price;
  char tif = tif::Day;
  std::string_view clOrdId = {};
};

inline std::size_t encodeEnterOrder(std::uint8_t *o, const NewOrder &x) noexcept {
  o[0] = 'O';
  put32(o + 1, x.userRef);
  o[5] = static_cast<std::uint8_t>(x.side);
  put32(o + 6, x.quantity);
  putAlpha(o + 10, x.symbol, 8);
  put64(o + 18, x.price);
  o[26] = static_cast<std::uint8_t>(x.tif);
  o[27] = 'Y'; // display: visible
  o[28] = 'P'; // capacity: principal
  o[29] = 'N'; // not an intermarket sweep
  o[30] = 'N'; // continuous market
  putAlpha(o + 31, x.clOrdId, 14);
  put16(o + 45, 0);
  return len::EnterOrder;
}

inline std::size_t encodeReplaceOrder(std::uint8_t *o, std::uint32_t origRef,
                                      std::uint32_t newRef, std::uint32_t qty,
                                      std::uint64_t price,
                                      char tifCode = tif::Day) noexcept {
  o[0] = 'U';
  put32(o + 1, origRef);
  put32(o + 5, newRef);
  put32(o + 9, qty);
  put64(o + 13, price);
  o[21] = static_cast<std::uint8_t>(tifCode);
  o[22] = 'Y';
  o[23] = 'N';
  putAlpha(o + 24, {}, 14);
  put16(o + 38, 0);
  return len::ReplaceOrder;
}

inline std::size_t encodeCancelOrder(std::uint8_t *o, std::uint32_t userRef,
                                     std::uint32_t intendedSize) noexcept {
  o[0] = 'X';
  put32(o + 1, userRef);
  put32(o + 5, intendedSize);
  return len::CancelOrder;
}

inline std::size_t encodeAccountQuery(std::uint8_t *o) noexcept {
  o[0] = 'Q';
  return len::AccountQuery;
}

inline std::size_t encodeToggle(std::uint8_t *o, char type,
                                std::uint32_t userRef) noexcept {
  o[0] = static_cast<std::uint8_t>(type); // 'D' or 'E'
  put32(o + 1, userRef);
  putAlpha(o + 5, {}, 4);
  put16(o + 9, 0);
  return len::OrderEntryToggle;
}

// What a client needs out of each response; decodeOutbound fills one and
// returns false for an unknown type or a short message.
struct Response {
  char type = 0;
  std::uint64_t ts = 0;
  std::uint32_t userRef = 0;
  std::uint32_t origUserRef = 0; // Replaced
  char side = 0;
  std::uint32_t quantity = 0; // Accepted/Replaced size, Executed or Canceled shares
  std::uint64_t symbol = 0;
  std::uint64_t price = 0;
  std::uint64_t orderRef = 0;
  std::uint64_t match = 0;
  char state = 0;     // Accepted/Replaced
  char liquidity = 0; // Executed
  char reason = 0;    // Canceled
  std::uint16_t rejectCode = 0;
  char event = 0; // System Event
};

inline bool decodeOutbound(const std::uint8_t *m, std::size_t n,
                           Response &r) noexcept {
  if (n == 0)
    return false;
  r = {};
  r.type = static_cast<char>(m[0]);
  auto need = [&](std::size_t k) { return n >= k; };
  switch (r.type) {
  case 'S':
    if (!need(len::SystemEvent))
      return false;
    r.ts = be64(m + 1);
    r.event = static_cast<char>(m[9]);
    return true;
  case 'A':
    if (!need(len::Accepted))
      return false;
    r.ts = be64(m + 1);
    r.userRef = be32(m + 9);
    r.side = static_cast<char>(m[13]);
    r.quantity = be32(m + 14);
    r.symbol = symbolKeyAt(m + 18);
    r.price = be64(m + 26);
    r.orderRef = be64(m + 36);
    r.state = static_cast<char>(m[47]);
    return true;
  case 'U':
    if (!need(len::Replaced))
      return false;
    r.ts = be64(m + 1);
    r.origUserRef = be32(m + 9);
    r.userRef = be32(m + 13);
    r.side = static_cast<char>(m[17]);
    r.quantity = be32(m + 18);
    r.symbol = symbolKeyAt(m + 22);
    r.price = be64(m + 30);
    r.orderRef = be64(m + 40);
    r.state = static_cast<char>(m[51]);
    return true;
  case 'C':
    if (!need(len::Canceled))
      return false;
    r.ts = be64(m + 1);
    r.userRef = be32(m + 9);
    r.quantity = be32(m + 13);
    r.reason = static_cast<char>(m[17]);
    return true;
  case 'E':
    if (!need(len::Executed))
      return false;
    r.ts = be64(m + 1);
    r.userRef = be32(m + 9);
    r.quantity = be32(m + 13);
    r.price = be64(m + 17);
    r.liquidity = static_cast<char>(m[25]);
    r.match = be64(m + 26);
    return true;
  case 'J':
    if (!need(len::Rejected))
      return false;
    r.ts = be64(m + 1);
    r.userRef = be32(m + 9);
    r.rejectCode = be16(m + 13);
    return true;
  case 'Q':
    if (!need(len::QueryResponse))
      return false;
    r.ts = be64(m + 1);
    r.userRef = be32(m + 9); // the next UserRefNum the account accepts
    return true;
  case 'G':
  case 'K':
    if (!need(len::ToggleResponse))
      return false;
    r.ts = be64(m + 1);
    r.userRef = be32(m + 9);
    return true;
  default:
    return false;
  }
}

}
