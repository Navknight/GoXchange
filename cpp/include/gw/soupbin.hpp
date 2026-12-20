#pragma once

// SoupBinTCP 3.00 (NASDAQ): the session layer OUCH runs on.
//
// Every logical packet is
//   offset 0  packet length  2 bytes, big-endian: bytes after this field
//   offset 2  packet type    1 byte
//   offset 3  payload        packet length - 1 bytes
// TCP is a byte stream, so a read can end in the middle of a packet or hold
// several; nextPacket() frames one packet at a time out of a receive buffer
// without copying it.
//
// Server to client: 'A' Login Accepted, 'J' Login Rejected, 'S' Sequenced
// Data (one OUCH message), 'H' Server Heartbeat, 'Z' End of Session.
// Client to server: 'L' Login Request, 'U' Unsequenced Data (one OUCH
// message), 'R' Client Heartbeat, 'O' Logout Request. '+' Debug either way.
//
// Sequenced packets carry no sequence number on the wire: both sides count
// them. The first one in a session is 1; Login Accepted says which number the
// next one will be, so a client that reconnects asks for the number after the
// last one it saw and the server replays from there.

#include "gw/wire.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace gw::soup {

namespace type {
inline constexpr char Debug = '+';
inline constexpr char LoginAccepted = 'A';
inline constexpr char LoginRejected = 'J';
inline constexpr char Sequenced = 'S';
inline constexpr char ServerHeartbeat = 'H';
inline constexpr char EndOfSession = 'Z';
inline constexpr char LoginRequest = 'L';
inline constexpr char Unsequenced = 'U';
inline constexpr char ClientHeartbeat = 'R';
inline constexpr char LogoutRequest = 'O';
} // namespace type

// Payload sizes (after the type byte).
inline constexpr std::size_t kLoginRequestPayload = 6 + 10 + 10 + 20;
inline constexpr std::size_t kLoginAcceptedPayload = 10 + 20;
inline constexpr std::size_t kLoginRejectedPayload = 1;
inline constexpr std::size_t kSessionWidth = 10;

// Login Rejected reason codes.
inline constexpr char kNotAuthorized = 'A';
inline constexpr char kSessionNotAvailable = 'S';

struct Packet {
  char type;
  const std::uint8_t *payload; // points into the receive buffer
  std::size_t size;            // payload bytes, type byte excluded
};

enum class Frame : std::uint8_t {
  Ok,       // `pkt` is valid and `consumed` bytes can be dropped
  NeedMore, // the buffer ends inside a packet; read more first
  Error,    // length 0 (no type byte) or over `maxLength`: drop the client
};

// The spec sets no maximum packet length; the server picks one (its largest
// valid inbound message) so a garbage length cannot make it wait forever for
// 64 KiB that never come.
inline Frame nextPacket(const std::uint8_t *buf, std::size_t n,
                        std::size_t maxLength, Packet &pkt,
                        std::size_t &consumed) noexcept {
  if (n < 2)
    return Frame::NeedMore;
  const std::size_t len = be16(buf);
  if (len == 0 || len > maxLength)
    return Frame::Error;
  if (n < 2 + len)
    return Frame::NeedMore;
  pkt = {static_cast<char>(buf[2]), buf + 3, len - 1};
  consumed = 2 + len;
  return Frame::Ok;
}

// Writes a packet header and copies `n` payload bytes; returns bytes written.
inline std::size_t writePacket(std::uint8_t *out, char type,
                               const void *payload, std::size_t n) noexcept {
  put16(out, static_cast<std::uint16_t>(n + 1));
  out[2] = static_cast<std::uint8_t>(type);
  if (n)
    std::memcpy(out + 3, payload, n);
  return n + 3;
}

// Numeric login fields are ASCII, padded with spaces. All spaces reads as 0.
inline bool parseNumber(const std::uint8_t *p, std::size_t width,
                        std::uint64_t &out) noexcept {
  std::size_t i = 0;
  while (i < width && p[i] == ' ')
    ++i;
  std::uint64_t v = 0;
  std::size_t digits = 0;
  for (; i < width && p[i] >= '0' && p[i] <= '9'; ++i, ++digits) {
    if (digits == 19) // 19 digits always fit in 64 bits; refuse a 20th
      return false;
    v = v * 10 + (p[i] - '0');
  }
  while (i < width && p[i] == ' ')
    ++i;
  if (i != width)
    return false;
  out = v;
  return true;
}

// Right-aligned, left-padded with spaces, as Login Accepted sends it.
inline void putNumber(std::uint8_t *p, std::size_t width,
                      std::uint64_t v) noexcept {
  std::size_t i = width;
  do {
    p[--i] = static_cast<std::uint8_t>('0' + v % 10);
    v /= 10;
  } while (v && i > 0);
  while (i > 0)
    p[--i] = ' ';
}

struct LoginRequest {
  std::string_view username; // padding removed
  std::string_view password;
  std::string_view session; // empty = the currently active session
  std::uint64_t sequence;   // next sequence number wanted; 0 = most recent
};

inline bool parseLoginRequest(const Packet &p, LoginRequest &out) noexcept {
  if (p.type != type::LoginRequest || p.size != kLoginRequestPayload)
    return false;
  out.username = alpha(p.payload, 6);
  out.password = alpha(p.payload + 6, 10);
  // The session ID is left-padded, so trim both ends.
  std::string_view s = alpha(p.payload + 16, 10);
  while (!s.empty() && s.front() == ' ')
    s.remove_prefix(1);
  out.session = s;
  return parseNumber(p.payload + 26, 20, out.sequence);
}

inline std::size_t writeLoginRequest(std::uint8_t *out,
                                     std::string_view username,
                                     std::string_view password,
                                     std::string_view session,
                                     std::uint64_t sequence) noexcept {
  std::uint8_t b[kLoginRequestPayload];
  putAlpha(b, username, 6);
  putAlpha(b + 6, password, 10);
  std::uint8_t s[kSessionWidth];
  std::memset(s, ' ', sizeof s);
  if (!session.empty()) {
    const std::size_t n = session.size() < 10 ? session.size() : 10;
    std::memcpy(s + 10 - n, session.data(), n);
  }
  std::memcpy(b + 16, s, 10);
  putNumber(b + 26, 20, sequence);
  return writePacket(out, type::LoginRequest, b, sizeof b);
}

inline std::size_t writeLoginAccepted(std::uint8_t *out,
                                      std::string_view session,
                                      std::uint64_t sequence) noexcept {
  std::uint8_t b[kLoginAcceptedPayload];
  std::memset(b, ' ', kSessionWidth);
  const std::size_t n = session.size() < 10 ? session.size() : 10;
  std::memcpy(b + 10 - n, session.data(), n); // left-padded with spaces
  putNumber(b + 10, 20, sequence);
  return writePacket(out, type::LoginAccepted, b, sizeof b);
}

inline std::size_t writeLoginRejected(std::uint8_t *out, char reason) noexcept {
  return writePacket(out, type::LoginRejected, &reason, 1);
}

}
