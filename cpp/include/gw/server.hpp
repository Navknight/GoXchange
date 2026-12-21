#pragma once

// The order-entry gateway: a TCP server speaking SoupBinTCP + OUCH 5.0 in
// front of the matching engine.
//
// Threads:
//   acceptor   accepts connections and starts one session thread for each.
//   session    one per connected client, pinned to its own core, busy-polls
//              its non-blocking socket. It owns everything about that
//              account: framing, OUCH decoding, the risk state, the order
//              table and the journal. Nothing on this path is shared, so the
//              risk checks need no locks.
//   engine     one, pinned, owns the books. Session threads push Commands
//              into one MPSC queue; the engine pushes Events into one SPSC
//              queue per account, read by that account's session thread.
//
// Why a thread per session rather than one thread polling every socket:
// each account's state then has exactly one writer, a slow or misbehaving
// client cannot delay another client's orders, and a pinned thread that
// never sleeps avoids the wake-up cost (several microseconds) of blocking in
// the kernel. The price is one core per connected client, which suits a
// handful of order-entry connections, not thousands.
//
// Cancel on disconnect: when a client goes away its live orders are
// cancelled before the account is released. The cancels are journaled, so a
// client that logs back in with its next sequence number receives them.

#include "gw/exchange.hpp"
#include "gw/session.hpp"
#include "gw/soupbin.hpp"
#include "lob/engine.hpp" // pinThisThread, cpuRelax
#include "lob/mpsc_queue.hpp"
#include "lob/spsc_queue.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace gw {

inline std::uint64_t monoNs() noexcept {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull +
         static_cast<std::uint64_t>(ts.tv_nsec);
}

// Wall-clock nanoseconds minus monotonic, so monotonic + offset is the time
// of day used for OUCH timestamps.
inline std::uint64_t wallOffsetNs() noexcept {
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  const std::uint64_t wall = static_cast<std::uint64_t>(ts.tv_sec) *
                                 1'000'000'000ull +
                             static_cast<std::uint64_t>(ts.tv_nsec);
  return wall - monoNs();
}

struct GatewayConfig {
  std::string bindAddress = "127.0.0.1";
  std::uint16_t port = 15000; // 0 = any free port
  std::string session = "GOX1";
  std::vector<SymbolConfig> symbols;
  std::vector<Account::Config> accounts;
  std::uint32_t maxOrdersPerBook = 1u << 16;
  int engineCore = -1;           // -1 = not pinned
  std::vector<int> sessionCores; // used round-robin; empty = not pinned
  // SoupBinTCP: a heartbeat after 1 s without sending; drop a client after
  // 15 s without hearing from it; 30 s to log in.
  std::uint64_t heartbeatNs = 1'000'000'000;
  std::uint64_t idleTimeoutNs = 15'000'000'000;
  std::uint64_t loginTimeoutNs = 30'000'000'000;
};

// Three accounts and three symbols for the demo, tests and benchmarks.
// Reference prices are made up for the collar; this is not market data.
inline GatewayConfig demoConfig() {
  GatewayConfig c;
  c.symbols = {{"AAPL", 190'0000}, {"MSFT", 420'0000}, {"NVDA", 130'0000}};
  const char *users[][2] = {{"TRADER", "secret"}, {"MAKER", "secret"},
                            {"LOAD", "secret"}};
  for (std::uint16_t i = 0; i < 3; ++i) {
    Account::Config a;
    a.id = i;
    a.username = users[i][0];
    a.password = users[i][1];
    c.accounts.push_back(a);
  }
  return c;
}

struct GatewayStats {
  std::atomic<std::uint64_t> connections{0}, loginRejects{0}, protocolErrors{0},
      timeouts{0};
};

class Gateway {
  static constexpr std::size_t kQueue = 1u << 16;
  using InQueue = lob::MpscQueue<Command, kQueue>;
  using OutQueue = lob::SpscQueue<Event, kQueue>;

  struct EngineSink {
    Gateway *g;
    void operator()(std::uint16_t account, const Event &e) const {
      OutQueue &q = *g->out_[account];
      while (!q.tryPush(e)) {
        if (!g->running_.load(std::memory_order_relaxed))
          return;
        lob::cpuRelax();
      }
    }
  };

  // Session threads hand commands to the engine through this.
  struct ToEngine {
    Gateway *g;
    void operator()(const Command &c) const {
      while (!g->in_.tryPush(c)) {
        if (!g->engineRunning_.load(std::memory_order_relaxed))
          return;
        lob::cpuRelax();
      }
    }
  };

public:
  explicit Gateway(GatewayConfig cfg)
      : cfg_(std::move(cfg)),
        matcher_(cfg_.symbols.size(), cfg_.maxOrdersPerBook,
                 cfg_.accounts.size(), maxAccountOrders(cfg_),
                 EngineSink{this}),
        inUse_(std::make_unique<std::atomic<bool>[]>(cfg_.accounts.size())) {
    const std::uint64_t now = monoNs(), offset = wallOffsetNs();
    for (std::size_t i = 0; i < cfg_.accounts.size(); ++i) {
      cfg_.accounts[i].id = static_cast<std::uint16_t>(i);
      accounts_.push_back(
          std::make_unique<Account>(cfg_.accounts[i], cfg_.symbols, now));
      accounts_.back()->setClockOffset(offset);
      out_.push_back(std::make_unique<OutQueue>());
    }
  }

  ~Gateway() { stop(); }
  Gateway(const Gateway &) = delete;
  Gateway &operator=(const Gateway &) = delete;

  // Binds, listens and starts the engine and acceptor threads.
  bool start(std::string *error = nullptr) {
    listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    ::setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg_.port);
    if (::inet_pton(AF_INET, cfg_.bindAddress.c_str(), &addr.sin_addr) != 1 ||
        ::bind(listenFd_, reinterpret_cast<sockaddr *>(&addr), sizeof addr) ||
        ::listen(listenFd_, 16)) {
      if (error)
        *error = std::string("bind/listen: ") + std::strerror(errno);
      ::close(listenFd_);
      listenFd_ = -1;
      return false;
    }
    socklen_t len = sizeof addr;
    ::getsockname(listenFd_, reinterpret_cast<sockaddr *>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    running_ = true;
    engineRunning_ = true;
    engine_ = std::thread([this] { engineLoop(); });
    acceptor_ = std::thread([this] { acceptLoop(); });
    return true;
  }

  void stop() {
    if (!running_.exchange(false))
      return;
    if (acceptor_.joinable())
      acceptor_.join();
    // Session threads cancel their orders on the way out, which needs the
    // engine, so they finish first.
    for (std::thread &t : sessions_)
      if (t.joinable())
        t.join();
    engineRunning_ = false;
    if (engine_.joinable())
      engine_.join();
    if (listenFd_ >= 0)
      ::close(listenFd_);
    listenFd_ = -1;
  }

  std::uint16_t port() const noexcept { return port_; }
  // Gateway-wide kill switch: cancels every account's orders and rejects new
  // ones until released. Safe to call from any thread or a signal handler.
  void setKillAll(bool on) noexcept {
    killAll_.store(on, std::memory_order_relaxed);
  }
  const GatewayStats &stats() const noexcept { return stats_; }
  // Only once stop() has returned: the accounts belong to session threads.
  const Account &account(std::size_t i) const { return *accounts_[i]; }
  std::size_t accountCount() const noexcept { return accounts_.size(); }
  bool connected(std::size_t i) const noexcept {
    return inUse_[i].load(std::memory_order_acquire);
  }

private:
  static std::uint32_t maxAccountOrders(const GatewayConfig &c) {
    std::uint32_t m = 1;
    for (const Account::Config &a : c.accounts)
      m = std::max(m, a.maxOrders);
    return m;
  }

  void engineLoop() {
    lob::pinThisThread(cfg_.engineCore);
    Command c;
    while (engineRunning_.load(std::memory_order_relaxed)) {
      if (in_.tryPop(c))
        matcher_.process(c);
      else
        lob::cpuRelax();
    }
  }

  void acceptLoop() {
    std::size_t next = 0;
    while (running_.load(std::memory_order_relaxed)) {
      pollfd p{listenFd_, POLLIN, 0};
      if (::poll(&p, 1, 50) <= 0)
        continue;
      const int fd = ::accept(listenFd_, nullptr, nullptr);
      if (fd < 0)
        continue;
      ++stats_.connections;
      const int core = cfg_.sessionCores.empty()
                           ? -1
                           : cfg_.sessionCores[next++ % cfg_.sessionCores.size()];
      sessions_.emplace_back([this, fd, core] { serve(fd, core); });
    }
  }

  struct Conn {
    int fd;
    std::vector<std::uint8_t> in = std::vector<std::uint8_t>(64 * 1024);
    std::vector<std::uint8_t> out = std::vector<std::uint8_t>(1 << 20);
    std::size_t inLen = 0, outLen = 0, outOff = 0;
    std::uint64_t lastRecv = 0, lastSend = 0;
  };

  // Reads what is available. Returns false if the peer closed or failed.
  static bool readSome(Conn &c, std::uint64_t now) {
    if (c.inLen == c.in.size())
      return false; // a packet larger than the buffer: framing caught it
    const ssize_t n = ::recv(c.fd, c.in.data() + c.inLen, c.in.size() - c.inLen,
                             MSG_DONTWAIT);
    if (n == 0)
      return false;
    if (n < 0)
      return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    c.inLen += static_cast<std::size_t>(n);
    c.lastRecv = now;
    return true;
  }

  // Writes what is buffered. Returns false if the socket failed.
  static bool writeSome(Conn &c, std::uint64_t now) {
    while (c.outOff < c.outLen) {
      const ssize_t n = ::send(c.fd, c.out.data() + c.outOff,
                               c.outLen - c.outOff, MSG_DONTWAIT | MSG_NOSIGNAL);
      if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        if (errno == EINTR)
          continue;
        return false;
      }
      c.outOff += static_cast<std::size_t>(n);
      c.lastSend = now;
    }
    if (c.outOff == c.outLen)
      c.outOff = c.outLen = 0;
    return true;
  }

  static void writeBlocking(int fd, const std::uint8_t *p, std::size_t n) {
    while (n > 0) {
      const ssize_t k = ::send(fd, p, n, MSG_NOSIGNAL);
      if (k <= 0 && errno != EINTR)
        return;
      if (k > 0) {
        p += k;
        n -= static_cast<std::size_t>(k);
      }
    }
  }

  static bool sameIgnoringCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
      return false;
    for (std::size_t i = 0; i < a.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(a[i])) !=
          std::tolower(static_cast<unsigned char>(b[i])))
        return false;
    return true;
  }

  // Waits for the Login Request and answers it. Returns the account index
  // and the first sequence number to send, or -1 (already answered).
  int login(Conn &c, std::uint64_t &firstSeq) {
    const std::uint64_t deadline = monoNs() + cfg_.loginTimeoutNs;
    soup::Packet p;
    std::size_t used = 0;
    for (;;) {
      if (!running_.load(std::memory_order_relaxed) || monoNs() > deadline)
        return -1;
      pollfd pf{c.fd, POLLIN, 0};
      if (::poll(&pf, 1, 20) <= 0)
        continue;
      if (!readSome(c, monoNs()))
        return -1;
      const soup::Frame f = soup::nextPacket(c.in.data(), c.inLen,
                                             1 + soup::kLoginRequestPayload, p, used);
      if (f == soup::Frame::Error)
        return -1;
      if (f == soup::Frame::Ok)
        break;
    }
    std::uint8_t reply[64];
    auto reject = [&](char why) {
      ++stats_.loginRejects;
      writeBlocking(c.fd, reply, soup::writeLoginRejected(reply, why));
      return -1;
    };
    soup::LoginRequest req;
    if (!soup::parseLoginRequest(p, req))
      return reject(soup::kNotAuthorized);
    int who = -1;
    for (std::size_t i = 0; i < accounts_.size(); ++i)
      if (sameIgnoringCase(req.username, cfg_.accounts[i].username) &&
          sameIgnoringCase(req.password, cfg_.accounts[i].password))
        who = static_cast<int>(i);
    if (who < 0)
      return reject(soup::kNotAuthorized);
    if (!req.session.empty() && req.session != cfg_.session)
      return reject(soup::kSessionNotAvailable);
    bool expected = false;
    // One connection per account: a second login waits until the first is
    // gone (its teardown cancels its orders).
    if (!inUse_[who].compare_exchange_strong(expected, true,
                                             std::memory_order_acquire))
      return reject(soup::kSessionNotAvailable);
    const Journal &j = accounts_[who]->journal();
    firstSeq = req.sequence == 0 ? j.nextSeq() : req.sequence;
    if (firstSeq > j.nextSeq() || firstSeq < j.oldest()) {
      // Asked for messages that do not exist yet, or that the ring no longer
      // holds: refuse rather than silently skip.
      inUse_[who].store(false, std::memory_order_release);
      return reject(soup::kSessionNotAvailable);
    }
    writeBlocking(c.fd, reply,
                  soup::writeLoginAccepted(reply, cfg_.session, firstSeq));
    std::memmove(c.in.data(), c.in.data() + used, c.inLen - used);
    c.inLen -= used;
    return who;
  }

  void serve(int fd, int core) {
    lob::pinThisThread(core);
    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    Conn c{fd};
    std::uint64_t sent = 0;
    const int who = login(c, sent);
    if (who < 0) {
      ::close(fd);
      return;
    }
    Account &acct = *accounts_[who];
    OutQueue &events = *out_[who];
    ToEngine send{this};
    Journal &journal = acct.journal();
    bool seenKill = false;
    c.lastRecv = c.lastSend = monoNs();
    constexpr std::size_t kMaxIn = 1 + ouch::len::MaxInbound;

    while (running_.load(std::memory_order_relaxed)) {
      const std::uint64_t now = monoNs();
      if (!readSome(c, now))
        break;
      std::size_t off = 0, used = 0;
      soup::Packet p{};
      bool drop = false, frame = true;
      while (frame && !drop) {
        switch (soup::nextPacket(c.in.data() + off, c.inLen - off, kMaxIn, p,
                                 used)) {
        case soup::Frame::NeedMore:
          frame = false;
          break;
        case soup::Frame::Error:
          drop = true;
          break;
        case soup::Frame::Ok:
          off += used;
          if (p.type == soup::type::Unsequenced) {
            const ouch::Decode d = acct.onMessage(p.payload, p.size, now, send);
            drop = d != ouch::Decode::Ok && d != ouch::Decode::Unknown;
          } else if (p.type == soup::type::LogoutRequest) {
            drop = true;
          } else if (p.type != soup::type::ClientHeartbeat &&
                     p.type != soup::type::Debug) {
            drop = true; // a second login or a server-side type
          }
          break;
        }
      }
      if (drop) {
        if (p.type != soup::type::LogoutRequest)
          ++stats_.protocolErrors;
        break;
      }
      if (off) {
        std::memmove(c.in.data(), c.in.data() + off, c.inLen - off);
        c.inLen -= off;
      }

      Event e;
      while (events.tryPop(e))
        acct.onEvent(e, now);

      const bool kill = killAll_.load(std::memory_order_relaxed);
      if (kill != seenKill) {
        acct.kill(kill, true, ouch::cancel::Supervisory, send);
        seenKill = kill;
      }

      // Journal -> socket. The journal is a ring: a client that stops
      // reading long enough to be lapped cannot be served and is dropped.
      if (journal.nextSeq() - sent > journal.capacity())
        break;
      while (sent < journal.nextSeq() && c.outLen + 3 + Journal::kSlot <= c.out.size()) {
        std::size_t n;
        const std::uint8_t *m = journal.at(sent++, n);
        c.outLen += soup::writePacket(c.out.data() + c.outLen,
                                      soup::type::Sequenced, m, n);
      }
      if (c.outLen == 0 && now - c.lastSend >= cfg_.heartbeatNs)
        c.outLen = soup::writePacket(c.out.data(), soup::type::ServerHeartbeat,
                                     nullptr, 0);
      if (!writeSome(c, now))
        break;
      if (now - c.lastRecv >= cfg_.idleTimeoutNs) {
        ++stats_.timeouts;
        break;
      }
    }

    // Cancel on disconnect, then wait for the engine to confirm every cancel
    // so the account is quiet before another connection can take it.
    acct.cancelAll(ouch::cancel::Supervisory, send);
    const std::uint64_t deadline = monoNs() + 2'000'000'000ull;
    while (acct.liveOrders() > 0 && monoNs() < deadline) {
      Event e;
      if (events.tryPop(e))
        acct.onEvent(e, monoNs());
      else
        lob::cpuRelax();
    }
    ::close(fd);
    inUse_[who].store(false, std::memory_order_release);
  }

  GatewayConfig cfg_;
  Matcher<EngineSink> matcher_;
  std::vector<std::unique_ptr<Account>> accounts_;
  std::vector<std::unique_ptr<OutQueue>> out_;
  std::unique_ptr<std::atomic<bool>[]> inUse_;
  InQueue in_;
  std::atomic<bool> running_{false}, engineRunning_{false}, killAll_{false};
  std::thread engine_, acceptor_;
  std::vector<std::thread> sessions_; // touched by the acceptor, then stop()
  int listenFd_ = -1;
  std::uint16_t port_ = 0;
  GatewayStats stats_;
};

}
