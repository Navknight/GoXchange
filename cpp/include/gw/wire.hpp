#pragma once

// Big-endian field writers and fixed-width ASCII helpers shared by the
// SoupBinTCP and OUCH codecs. The readers (be16/be32/be64) are the ITCH
// decoder's: memcpy into a local, then a byte swap, which compiles to one
// movbe and has no alignment requirement.

#include "itch/itch.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace gw {
using itch::be16;
using itch::be32;
using itch::be64;

inline void put16(std::uint8_t *p, std::uint16_t v) noexcept {
  v = __builtin_bswap16(v);
  std::memcpy(p, &v, sizeof v);
}
inline void put32(std::uint8_t *p, std::uint32_t v) noexcept {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, sizeof v);
}
inline void put64(std::uint8_t *p, std::uint64_t v) noexcept {
  v = __builtin_bswap64(v);
  std::memcpy(p, &v, sizeof v);
}

// Alpha fields are left-justified and padded on the right with spaces.
inline void putAlpha(std::uint8_t *p, std::string_view s,
                     std::size_t width) noexcept {
  const std::size_t n = s.size() < width ? s.size() : width;
  if (n) // an empty view may hold a null pointer
    std::memcpy(p, s.data(), n);
  std::memset(p + n, ' ', width - n);
}

// The field without its right padding.
inline std::string_view alpha(const void *p, std::size_t width) noexcept {
  const char *c = static_cast<const char *>(p);
  while (width > 0 && c[width - 1] == ' ')
    --width;
  return {c, width};
}

// An 8-byte symbol as one integer, so a lookup is an integer compare.
inline std::uint64_t symbolKeyAt(const void *p) noexcept {
  std::uint64_t k;
  std::memcpy(&k, p, sizeof k);
  return k;
}
inline std::uint64_t symbolKey(std::string_view s) noexcept {
  std::uint8_t b[8];
  putAlpha(b, s, 8);
  return symbolKeyAt(b);
}

}
