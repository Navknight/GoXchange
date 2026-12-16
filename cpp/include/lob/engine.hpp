#pragma once

#include "lob/order_book.hpp"
#include "lob/spsc_queue.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

#if defined(__x86_64__)
#include <immintrin.h>
#endif
#if defined(__linux__)
#include <pthread.h>
#endif

namespace lob {
inline void cpuRelax() noexcept {
#if defined(__x86_64__)
  _mm_pause();
#endif
}

inline void pinThisThread(int cpu) noexcept {
#if defined(__linux__)
  if (cpu < 0)
    return;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#endif
}

struct Command {
  enum class Type : std::uint8_t { Submit, Cancel, Modify };
  Type type = Type::Submit;
  OrderRequest order{};
  OrderId id = kInvalidOrderId;
  Price newPrice = 0;
  Qty newQuantity = 0;
  std::uint64_t timestamp = 0;
};
static_assert(sizeof(Command) == 64);

struct Event {
  enum class Type : std::uint8_t { Report, Trade };
  Type type = Type::Report;
  std::uint64_t timestamp = 0;
  union {
    ExecutionReport report{};
    Trade trade;
  };
};
static_assert(sizeof(Event) <= 64);

template <std::size_t InCapacity = (1u << 16),
          std::size_t OutCapacity = (1u << 16)>
class Engine {
  using Outbound = SpscQueue<Event, OutCapacity>;

  // Gives up once the engine is stopping, so stop() cannot hang on a full
  // queue nobody is reading.
  static void publish(Outbound &out, const std::atomic<bool> &running,
                      const Event &e) noexcept {
    while (!out.tryPush(e)) {
      if (!running.load(std::memory_order_relaxed))
        return;
      cpuRelax();
    }
  }

  struct Publisher {
    Outbound *out;
    const std::atomic<bool> *running;
    void onTrade(const Trade &t) noexcept {
      Event e;
      e.type = Event::Type::Trade;
      e.trade = t;
      publish(*out, *running, e);
    }
  };

public:
  explicit Engine(std::uint32_t maxOrders = 1u << 20, int cpu = -1)
      : book_(maxOrders, Publisher{&out_, &running_}), cpu_(cpu) {}

  ~Engine() { stop(); }

  void start() {
    running_ = true;
    thread_ = std::thread([this] { run(); });
  }

  void stop() {
    running_ = false;
    if (thread_.joinable())
      thread_.join();
  }

  bool trySend(const Command &c) noexcept { return in_.tryPush(c); }
  bool tryReceive(Event &e) noexcept { return out_.tryPop(e); }

private:
  void run() {
    pinThisThread(cpu_);
    Command c;
    while (running_.load(std::memory_order_relaxed)) {
      if (!in_.tryPop(c)) {
        cpuRelax();
        continue;
      }
      Event e;
      e.timestamp = c.timestamp;
      switch (c.type) {
      case Command::Type::Submit:
        e.report = book_.submit(c.order);
        break;
      case Command::Type::Cancel:
        e.report = book_.cancel(c.id, c.order.trader);
        break;
      case Command::Type::Modify:
        e.report =
            book_.modify(c.id, c.order.trader, c.newPrice, c.newQuantity);
        break;
      }
      publish(out_, running_, e);
    }
  }

  SpscQueue<Command, InCapacity> in_;
  Outbound out_;
  OrderBook<Publisher> book_;
  int cpu_;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}
