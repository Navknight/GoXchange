#pragma once

// NASDAQ TotalView-ITCH 5.0 decoder.
//
// File framing (the format NASDAQ publishes its sample files in): every
// message is preceded by a 2-byte big-endian length, then the message itself.
// The first message byte is the type letter. All integers are big-endian and
// unsigned; prices are 4-byte integers with 4 implied decimals ($1 = 10000).
//
// Every message starts with the same 11-byte header:
//   offset 0  type            1 byte  ('A', 'E', ...)
//   offset 1  stock locate    2 bytes (per-day symbol index, 0 = none)
//   offset 3  tracking number 2 bytes
//   offset 5  timestamp       6 bytes (ns since midnight, a 48-bit integer)
//
// The decoder is zero-copy: it reads fields straight out of the caller's
// buffer (an mmap'd file in the replay tool). It never allocates and has no
// virtual calls: the handler is a template parameter, so each on*() call is
// resolved at compile time and usually inlined.
//
// Bounds are checked once per message, at the frame: the 2-byte length must
// fit, the message must fit inside the buffer, and a known message type must
// have exactly its specified length. After that the field reads are unchecked
// fixed-offset loads.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace itch {

// ---- big-endian field readers ---------------------------------------------
// memcpy into a local is how you do an unaligned load without undefined
// behaviour; the compiler turns memcpy + bswap into a single `movbe` (or
// mov + bswap) instruction.
inline std::uint16_t be16(const std::uint8_t *p) noexcept {
  std::uint16_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap16(v);
}
inline std::uint32_t be32(const std::uint8_t *p) noexcept {
  std::uint32_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap32(v);
}
inline std::uint64_t be64(const std::uint8_t *p) noexcept {
  std::uint64_t v;
  std::memcpy(&v, p, sizeof v);
  return __builtin_bswap64(v);
}
// The timestamp is 6 bytes: high 2 bytes, then low 4 bytes.
inline std::uint64_t be48(const std::uint8_t *p) noexcept {
  return std::uint64_t{be16(p)} << 32 | be32(p + 2);
}

// ---- message lengths (ITCH 5.0 specification, section 4) ------------------
namespace len {
inline constexpr std::size_t SystemEvent = 12;
inline constexpr std::size_t StockDirectory = 39;
inline constexpr std::size_t AddOrder = 36;
inline constexpr std::size_t AddOrderMpid = 40;
inline constexpr std::size_t OrderExecuted = 31;
inline constexpr std::size_t OrderExecutedWithPrice = 36;
inline constexpr std::size_t OrderCancel = 23;
inline constexpr std::size_t OrderDelete = 19;
inline constexpr std::size_t OrderReplace = 35;
inline constexpr std::size_t Trade = 44;
} // namespace len

// ---- decoded messages -----------------------------------------------------
// Small value structs built on the stack from the buffer; `stock` and `mpid`
// point into the buffer (8 and 4 space-padded ASCII bytes, not
// NUL-terminated).
struct Header {
  char type;
  std::uint16_t locate;
  std::uint16_t tracking;
  std::uint64_t timestamp;
};

struct SystemEvent {
  Header h;
  char event; // 'O' start of messages, 'S' start of system hours, 'Q' market
              // open, 'M' market close, 'E' end of system hours, 'C' end
};

struct StockDirectory {
  Header h;
  const char *stock;
  char marketCategory;
  char financialStatus;
  std::uint32_t roundLotSize;
};

struct AddOrder { // 'A', and 'F' when mpid != nullptr
  Header h;
  std::uint64_t ref;
  char side; // 'B' or 'S'
  std::uint32_t shares;
  const char *stock;
  std::uint32_t price;
  const char *mpid;
};

struct OrderExecuted { // 'E': executed at the order's own price
  Header h;
  std::uint64_t ref;
  std::uint32_t shares;
  std::uint64_t match;
};

struct OrderExecutedWithPrice { // 'C': executed at a different price (crosses)
  Header h;
  std::uint64_t ref;
  std::uint32_t shares;
  std::uint64_t match;
  char printable;
  std::uint32_t price;
};

struct OrderCancel { // 'X': partial cancel, `shares` removed
  Header h;
  std::uint64_t ref;
  std::uint32_t shares;
};

struct OrderDelete { // 'D': whole order removed
  Header h;
  std::uint64_t ref;
};

struct OrderReplace { // 'U': cancel `oldRef`, add `newRef` on the same side
  Header h;
  std::uint64_t oldRef;
  std::uint64_t newRef;
  std::uint32_t shares;
  std::uint32_t price;
};

struct Trade { // 'P': execution of a non-displayed order; no book change
  Header h;
  std::uint64_t ref;
  char side;
  std::uint32_t shares;
  const char *stock;
  std::uint32_t price;
  std::uint64_t match;
};

enum class Error : std::uint8_t {
  None,
  TruncatedLength,  // 1 byte left where a 2-byte length should be
  TruncatedMessage, // the length says the message runs past the buffer
  EmptyMessage,     // length 0: no type byte
  BadLength,        // known type with a length that is not its fixed size
};

inline const char *describe(Error e) noexcept {
  switch (e) {
  case Error::None:
    return "ok";
  case Error::TruncatedLength:
    return "truncated length prefix at end of input";
  case Error::TruncatedMessage:
    return "message runs past end of input (truncated file?)";
  case Error::EmptyMessage:
    return "zero-length message";
  case Error::BadLength:
    return "known message type with wrong length (corrupt or not ITCH 5.0)";
  }
  return "unknown";
}

// Walks a buffer of length-prefixed messages one message at a time, so the
// caller can time each message. The handler implements any subset of
//   onSystemEvent, onStockDirectory, onAddOrder, onOrderExecuted,
//   onOrderExecutedWithPrice, onOrderCancel, onOrderDelete, onOrderReplace,
//   onTrade, onOther(char type, const uint8_t *msg, size_t len)
// and missing ones are skipped (checked with `requires` at compile time).
class Reader {
public:
  Reader(const void *data, std::size_t size) noexcept
      : p_(static_cast<const std::uint8_t *>(data)), size_(size) {}

  // Decodes the next message and passes it to `h`. Returns false at the end
  // of the buffer or on a framing error; error() tells which.
  template <typename H> bool next(H &h) {
    const std::size_t left = size_ - off_;
    if (left == 0) [[unlikely]]
      return false;
    if (left < 2) [[unlikely]]
      return fail(Error::TruncatedLength);
    const std::size_t n = be16(p_ + off_);
    if (n == 0) [[unlikely]]
      return fail(Error::EmptyMessage);
    if (n > left - 2) [[unlikely]]
      return fail(Error::TruncatedMessage);
    const std::uint8_t *m = p_ + off_ + 2;
    if (!dispatch(m, n, h)) [[unlikely]]
      return fail(Error::BadLength);
    off_ += 2 + n;
    ++count_;
    return true;
  }

  // Decodes up to `limit` messages; returns how many were decoded.
  template <typename H>
  std::size_t run(H &h, std::size_t limit = ~std::size_t{0}) {
    const std::size_t start = count_;
    while (count_ - start < limit && next(h)) {
    }
    return count_ - start;
  }

  Error error() const noexcept { return error_; }
  std::size_t offset() const noexcept { return off_; } // of the failing frame
  std::size_t count() const noexcept { return count_; }

private:
  bool fail(Error e) noexcept {
    error_ = e;
    return false;
  }

  static Header header(const std::uint8_t *m) noexcept {
    return {static_cast<char>(m[0]), be16(m + 1), be16(m + 3), be48(m + 5)};
  }

  static const char *chars(const std::uint8_t *p) noexcept {
    return reinterpret_cast<const char *>(p);
  }

  // Returns false only for a known type whose length is wrong. Offsets below
  // are from the ITCH 5.0 spec, counted from the type byte.
  template <typename H>
  static bool dispatch(const std::uint8_t *m, std::size_t n, H &h) {
    switch (static_cast<char>(m[0])) {
    case 'S':
      if (n != len::SystemEvent)
        return false;
      if constexpr (requires { h.onSystemEvent(SystemEvent{}); })
        h.onSystemEvent(SystemEvent{header(m), static_cast<char>(m[11])});
      return true;
    case 'R':
      if (n != len::StockDirectory)
        return false;
      if constexpr (requires { h.onStockDirectory(StockDirectory{}); })
        h.onStockDirectory(
            StockDirectory{header(m), chars(m + 11), static_cast<char>(m[19]),
                           static_cast<char>(m[20]), be32(m + 21)});
      return true;
    case 'A':
    case 'F': {
      const bool mpid = m[0] == 'F';
      if (n != (mpid ? len::AddOrderMpid : len::AddOrder))
        return false;
      if constexpr (requires { h.onAddOrder(AddOrder{}); })
        h.onAddOrder(AddOrder{header(m), be64(m + 11), static_cast<char>(m[19]),
                              be32(m + 20), chars(m + 24), be32(m + 32),
                              mpid ? chars(m + 36) : nullptr});
      return true;
    }
    case 'E':
      if (n != len::OrderExecuted)
        return false;
      if constexpr (requires { h.onOrderExecuted(OrderExecuted{}); })
        h.onOrderExecuted(
            OrderExecuted{header(m), be64(m + 11), be32(m + 19), be64(m + 23)});
      return true;
    case 'C':
      if (n != len::OrderExecutedWithPrice)
        return false;
      if constexpr (requires {
                      h.onOrderExecutedWithPrice(OrderExecutedWithPrice{});
                    })
        h.onOrderExecutedWithPrice(OrderExecutedWithPrice{
            header(m), be64(m + 11), be32(m + 19), be64(m + 23),
            static_cast<char>(m[31]), be32(m + 32)});
      return true;
    case 'X':
      if (n != len::OrderCancel)
        return false;
      if constexpr (requires { h.onOrderCancel(OrderCancel{}); })
        h.onOrderCancel(OrderCancel{header(m), be64(m + 11), be32(m + 19)});
      return true;
    case 'D':
      if (n != len::OrderDelete)
        return false;
      if constexpr (requires { h.onOrderDelete(OrderDelete{}); })
        h.onOrderDelete(OrderDelete{header(m), be64(m + 11)});
      return true;
    case 'U':
      if (n != len::OrderReplace)
        return false;
      if constexpr (requires { h.onOrderReplace(OrderReplace{}); })
        h.onOrderReplace(OrderReplace{header(m), be64(m + 11), be64(m + 19),
                                      be32(m + 27), be32(m + 31)});
      return true;
    case 'P':
      if (n != len::Trade)
        return false;
      if constexpr (requires { h.onTrade(Trade{}); })
        h.onTrade(Trade{header(m), be64(m + 11), static_cast<char>(m[19]),
                        be32(m + 20), chars(m + 24), be32(m + 32),
                        be64(m + 36)});
      return true;
    default:
      // Any other type (trading action, NOII, Reg SHO, ...) is skipped using
      // its length prefix, so an unknown or future type never desyncs us.
      if constexpr (requires { h.onOther(char{}, m, n); })
        h.onOther(static_cast<char>(m[0]), m, n);
      return true;
    }
  }

  const std::uint8_t *p_;
  std::size_t size_;
  std::size_t off_ = 0;
  std::size_t count_ = 0;
  Error error_ = Error::None;
};

} // namespace itch
