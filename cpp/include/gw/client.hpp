#pragma once

// A small SoupBinTCP + OUCH client for the tools and tests: blocking connect
// and login, then send() requests and next() responses with a timeout. It
// counts sequenced messages the way the protocol expects (Login Accepted
// gives the first number) and sends a Client Heartbeat after a second
// without sending anything.

#include "gw/ouch.hpp"
#include "gw/soupbin.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace gw {

class Client {
public:
  Client() = default;
  ~Client() { close(); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  // Connects and logs in. `sequence` is the next sequenced message wanted
  // (1 = from the start, 0 = only new ones). Returns false on failure;
  // loginReject() then says why if the server answered.
  bool connect(const std::string &host, std::uint16_t port,
               const std::string &user, const std::string &password,
               std::uint64_t sequence = 1, const std::string &session = "",
               int timeoutMs = 2000) {
    close();
    reject_ = 0;
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        ::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof addr) != 0) {
      close();
      return false;
    }
    const int one = 1;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    std::uint8_t b[64];
    if (!sendRaw(b, soup::writeLoginRequest(b, user, password, session, sequence)))
      return false;
    soup::Packet p;
    if (!readPacket(p, timeoutMs))
      return false;
    if (p.type == soup::type::LoginRejected && p.size == 1) {
      reject_ = static_cast<char>(p.payload[0]);
      close();
      return false;
    }
    if (p.type != soup::type::LoginAccepted || p.size != soup::kLoginAcceptedPayload ||
        !soup::parseNumber(p.payload + 10, 20, nextSeq_)) {
      close();
      return false;
    }
    session_ = std::string(alpha(p.payload, 10));
    session_.erase(0, session_.find_first_not_of(' '));
    return true;
  }

  // Sends one OUCH message in an Unsequenced Data packet.
  bool send(const std::uint8_t *msg, std::size_t n) {
    std::uint8_t b[3 + ouch::len::MaxInbound];
    return sendRaw(b, soup::writePacket(b, soup::type::Unsequenced, msg, n));
  }

  bool sendRaw(const void *data, std::size_t n) {
    const auto *p = static_cast<const std::uint8_t *>(data);
    while (n > 0) {
      const ssize_t k = ::send(fd_, p, n, MSG_NOSIGNAL);
      if (k < 0 && errno == EINTR)
        continue;
      if (k <= 0) {
        close();
        return false;
      }
      p += k;
      n -= static_cast<std::size_t>(k);
    }
    lastSend_ = clock::now();
    return true;
  }

  // OUCH Account Query: the next UserRefNum the gateway will accept, or 0.
  // Call right after login, before sending orders; other messages read
  // while waiting are dropped.
  std::uint32_t nextUserRef(int timeoutMs = 2000) {
    std::uint8_t b[4];
    if (!send(b, ouch::encodeAccountQuery(b)))
      return 0;
    ouch::Response r;
    while (next(r, timeoutMs))
      if (r.type == 'Q')
        return r.userRef;
    return 0;
  }

  bool logout() {
    std::uint8_t b[3];
    return sendRaw(b, soup::writePacket(b, soup::type::LogoutRequest, nullptr, 0));
  }

  // Waits up to `timeoutMs` (0 = only what is already here) for the next
  // sequenced message; heartbeats are consumed. The bytes stay valid until
  // the next call. Returns false on timeout, end of session or a closed
  // socket (then connected() is false).
  bool nextRaw(const std::uint8_t *&msg, std::size_t &n, int timeoutMs) {
    soup::Packet p;
    const auto deadline = clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - clock::now())
                            .count();
      if (!readPacket(p, left > 0 ? static_cast<int>(left) : 0))
        return false;
      if (p.type == soup::type::Sequenced) {
        ++nextSeq_;
        msg = p.payload;
        n = p.size;
        return true;
      }
      if (p.type == soup::type::EndOfSession) {
        close();
        return false;
      }
    }
  }

  bool next(ouch::Response &r, int timeoutMs) {
    const std::uint8_t *m;
    std::size_t n;
    while (nextRaw(m, n, timeoutMs))
      if (ouch::decodeOutbound(m, n, r))
        return true;
    return false;
  }

  void close() {
    if (fd_ >= 0)
      ::close(fd_);
    fd_ = -1;
    len_ = off_ = 0;
  }

  // Spin on the socket instead of sleeping in poll(): no wake-up latency,
  // one core at 100%.
  void setBusyPoll(bool on) noexcept { busy_ = on; }
  bool connected() const noexcept { return fd_ >= 0; }
  char loginReject() const noexcept { return reject_; }
  std::uint64_t nextSeq() const noexcept { return nextSeq_; }
  const std::string &session() const noexcept { return session_; }
  int fd() const noexcept { return fd_; }

private:
  using clock = std::chrono::steady_clock;

  void heartbeat() {
    if (fd_ >= 0 && clock::now() - lastSend_ >= std::chrono::seconds(1)) {
      std::uint8_t b[3];
      sendRaw(b, soup::writePacket(b, soup::type::ClientHeartbeat, nullptr, 0));
    }
  }

  // Frames the next packet, reading as needed for up to `timeoutMs`.
  bool readPacket(soup::Packet &p, int timeoutMs) {
    const auto deadline = clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
      if (fd_ < 0)
        return false;
      std::size_t used;
      switch (soup::nextPacket(buf_.data() + off_, len_ - off_, 0xFFFF, p, used)) {
      case soup::Frame::Ok:
        off_ += used;
        return true;
      case soup::Frame::Error:
        close();
        return false;
      case soup::Frame::NeedMore:
        break;
      }
      if (off_ > 0) { // keep the partial packet at the front
        std::memmove(buf_.data(), buf_.data() + off_, len_ - off_);
        len_ -= off_;
        off_ = 0;
      }
      heartbeat();
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - clock::now())
                            .count();
      pollfd pf{fd_, POLLIN, 0};
      const int wait = busy_ || left <= 0 ? 0 : static_cast<int>(left < 250 ? left : 250);
      if (::poll(&pf, 1, wait) <= 0) {
        if (left <= 0)
          return false;
        continue;
      }
      const ssize_t k = ::recv(fd_, buf_.data() + len_, buf_.size() - len_, 0);
      if (k <= 0) {
        close();
        return false;
      }
      len_ += static_cast<std::size_t>(k);
    }
  }

  int fd_ = -1;
  std::vector<std::uint8_t> buf_ = std::vector<std::uint8_t>(1 << 20);
  std::size_t len_ = 0, off_ = 0;
  std::uint64_t nextSeq_ = 0;
  std::string session_;
  char reject_ = 0;
  bool busy_ = false;
  clock::time_point lastSend_ = clock::now();
};

}
