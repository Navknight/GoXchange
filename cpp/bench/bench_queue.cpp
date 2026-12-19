#include "lob/engine.hpp"
#include "lob/mpsc_queue.hpp"
#include "lob/spsc_queue.hpp"
#include "timing.hpp"

#if __has_include(<rigtorp/SPSCQueue.h>)
#include <rigtorp/SPSCQueue.h>
#define LOB_HAVE_RIGTORP 1
#endif

#if __has_include(<boost/lockfree/spsc_queue.hpp>)
#include <boost/lockfree/queue.hpp>
#include <boost/lockfree/spsc_queue.hpp>
#define LOB_HAVE_BOOST 1
// Boost 1.92's freelist trips this warning in its own code when inlined.
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

using namespace lob;

namespace {

template <typename T, std::size_t Capacity> class UnpaddedSpsc {
public:
  UnpaddedSpsc() : slots_(new T[Capacity]) {}
  ~UnpaddedSpsc() { delete[] slots_; }
  bool tryPush(const T &value) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail - head_.load(std::memory_order_acquire) == Capacity)
      return false;
    slots_[tail & (Capacity - 1)] = value;
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }
  bool tryPop(T &out) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    if (head == tail_.load(std::memory_order_acquire))
      return false;
    out = slots_[head & (Capacity - 1)];
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

private:
  std::atomic<std::size_t> tail_{0};
  std::atomic<std::size_t> head_{0};
  T *slots_;
};

template <typename T, std::size_t Capacity> class MutexQueue {
public:
  bool tryPush(const T &value) {
    std::lock_guard lock(m_);
    if (q_.size() == Capacity)
      return false;
    q_.push_back(value);
    return true;
  }
  bool tryPop(T &out) {
    std::lock_guard lock(m_);
    if (q_.empty())
      return false;
    out = q_.front();
    q_.pop_front();
    return true;
  }

private:
  std::mutex m_;
  std::deque<T> q_;
};

// The usual blocking baseline: std::queue behind a mutex, with condition
// variables so an idle side sleeps instead of spinning.
template <typename T, std::size_t Capacity> class CondvarQueue {
public:
  void blockingPush(const T &value) {
    {
      std::unique_lock lock(m_);
      notFull_.wait(lock, [&] { return q_.size() < Capacity; });
      q_.push(value);
    }
    notEmpty_.notify_one();
  }
  void blockingPop(T &out) {
    {
      std::unique_lock lock(m_);
      notEmpty_.wait(lock, [&] { return !q_.empty(); });
      out = q_.front();
      q_.pop();
    }
    notFull_.notify_one();
  }

private:
  std::mutex m_;
  std::condition_variable notEmpty_, notFull_;
  std::queue<T> q_;
};

#ifdef LOB_HAVE_BOOST
template <typename BoostQueue> class BoostAdapter {
public:
  bool tryPush(const typename BoostQueue::value_type &value) {
    return q_.push(value);
  }
  bool tryPop(typename BoostQueue::value_type &out) { return q_.pop(out); }

private:
  BoostQueue q_;
};
#endif

#ifdef LOB_HAVE_RIGTORP
template <typename T, std::size_t Capacity> class RigtorpQueue {
public:
  RigtorpQueue() : q_(Capacity) {}
  bool tryPush(const T &value) { return q_.try_push(value); }
  bool tryPop(T &out) {
    T *p = q_.front();
    if (!p)
      return false;
    out = *p;
    q_.pop();
    return true;
  }

private:
  rigtorp::SPSCQueue<T> q_;
};
#endif

constexpr std::size_t kCap = 1024;
constexpr int kConsumerCpu = 2;
constexpr int kProducerCpu = 4;

// Lock-free queues spin on try*, the condvar queue blocks.
template <typename Q, typename T> void push(Q &q, const T &v) {
  if constexpr (requires { q.blockingPush(v); })
    q.blockingPush(v);
  else
    while (!q.tryPush(v))
      cpuRelax();
}
template <typename Q, typename T> void pop(Q &q, T &v) {
  if constexpr (requires { q.blockingPop(v); })
    q.blockingPop(v);
  else
    while (!q.tryPop(v)) {
    }
}

template <typename Q>
double throughput(std::uint64_t total, int producers) {
  Q q;
  const std::uint64_t each = total / producers;
  std::atomic<int> ready{0};
  std::vector<std::thread> threads;
  for (int p = 0; p < producers; ++p)
    threads.emplace_back([&, p] {
      pinThisThread(kProducerCpu + 2 * p);
      ready.fetch_add(1);
      while (ready.load() <= producers)
        cpuRelax();
      for (std::uint64_t i = 0; i < each; ++i)
        push(q, i);
    });
  pinThisThread(kConsumerCpu);
  while (ready.load() < producers)
    cpuRelax();
  const auto start = std::chrono::steady_clock::now();
  ready.fetch_add(1);
  std::uint64_t v = 0;
  for (std::uint64_t got = 0; got < each * producers; ++got)
    pop(q, v);
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  for (auto &t : threads)
    t.join();
  return static_cast<double>(each * producers) / secs / 1e6;
}

// Producer stamps each item only when the queue is empty enough to measure
// transit rather than queueing: it waits for the consumer to drain first.
template <typename Q> bench::Summary latency(std::uint64_t samples) {
  Q q;
  std::atomic<bool> go{false};
  std::thread producer([&] {
    pinThisThread(kProducerCpu);
    while (!go.load(std::memory_order_acquire))
      cpuRelax();
    for (std::uint64_t i = 0; i < samples; ++i) {
      const std::uint64_t t = bench::now();
      push(q, t);
      const std::uint64_t until = t + 2000;
      while (bench::now() < until)
        cpuRelax();
    }
  });
  pinThisThread(kConsumerCpu);
  std::vector<std::uint64_t> ticks;
  ticks.reserve(samples);
  go.store(true, std::memory_order_release);
  for (std::uint64_t v; ticks.size() < samples;) {
    pop(q, v);
    ticks.push_back(bench::now() - v);
  }
  producer.join();
  return bench::summarize(ticks);
}

// Round trip: the stamp goes out on one queue, the echo thread sends it back
// on a second queue of the same type, and the stamping thread reads the clock
// again. One clock, so no cross-core TSC assumption.
template <typename Q> bench::Summary roundTrip(std::uint64_t samples) {
  Q ping, pong;
  std::thread echo([&] {
    pinThisThread(kProducerCpu);
    for (std::uint64_t i = 0, v; i < samples; ++i) {
      pop(ping, v);
      push(pong, v);
    }
  });
  pinThisThread(kConsumerCpu);
  std::vector<std::uint64_t> ticks;
  ticks.reserve(samples);
  for (std::uint64_t i = 0, v; i < samples; ++i) {
    push(ping, bench::now());
    pop(pong, v);
    ticks.push_back(bench::now() - v);
  }
  echo.join();
  return bench::summarize(ticks);
}

template <typename Q>
void run(const std::string &name, std::uint64_t total, std::uint64_t samples,
         int producers = 1) {
  const double mops = throughput<Q>(total, producers);
  std::printf("%-26s %3d %9.1f", name.c_str(), producers, mops);
  if (producers == 1) {
    const bench::Summary o = latency<Q>(samples);
    const bench::Summary r = roundTrip<Q>(samples);
    std::printf("  %7.1f %7.1f %8.1f  %7.1f %7.1f %8.1f", o.p50, o.p99,
                o.p999, r.p50, r.p99, r.p999);
  }
  std::printf("\n");
}

} // namespace

int main(int argc, char **argv) {
  const std::uint64_t total =
      argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 20'000'000;
  const std::uint64_t samples =
      argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 100'000;
  using T = std::uint64_t;
  std::printf("producer cores %d,%d,..., consumer core %d, capacity %zu, "
              "%llu items per throughput run, %llu latency samples\n",
              kProducerCpu, kProducerCpu + 2, kConsumerCpu, kCap,
              static_cast<unsigned long long>(total),
              static_cast<unsigned long long>(samples));
  std::printf("%-26s %3s %9s  %25s  %25s\n", "", "", "", "one-way ns",
              "round trip ns");
  std::printf("%-26s %3s %9s  %7s %7s %8s  %7s %7s %8s\n", "queue", "P",
              "Mops/s", "p50", "p99", "p99.9", "p50", "p99", "p99.9");
  // Untimed warm-up: without it the first row's one-way p99.9 was 2 to 6x
  // higher than a repeat of the same row in the same process.
  throughput<SpscQueue<T, kCap>>(total, 1);
  latency<SpscQueue<T, kCap>>(samples);
  roundTrip<SpscQueue<T, kCap>>(samples);
  run<SpscQueue<T, kCap>>("SpscQueue", total, samples);
  run<UnpaddedSpsc<T, kCap>>("unpadded spsc", total, samples);
  run<MutexQueue<T, kCap>>("mutex+deque (spin)", total, samples);
  run<CondvarQueue<T, kCap>>("mutex+condvar std::queue", total, samples);
#ifdef LOB_HAVE_BOOST
  run<BoostAdapter<boost::lockfree::spsc_queue<
      T, boost::lockfree::capacity<kCap>>>>("boost spsc_queue", total,
                                            samples);
#endif
#ifdef LOB_HAVE_RIGTORP
  run<RigtorpQueue<T, kCap>>("rigtorp SPSCQueue", total, samples);
#endif
  run<MpscQueue<T, kCap>>("MpscQueue", total, samples);
#ifdef LOB_HAVE_BOOST
  run<BoostAdapter<boost::lockfree::queue<T, boost::lockfree::capacity<kCap>>>>(
      "boost lockfree::queue", total, samples);
#endif
  run<MpscQueue<T, kCap>>("MpscQueue", total, samples, 4);
  run<MutexQueue<T, kCap>>("mutex+deque (spin)", total, samples, 4);
  run<CondvarQueue<T, kCap>>("mutex+condvar std::queue", total, samples, 4);
#ifdef LOB_HAVE_BOOST
  run<BoostAdapter<boost::lockfree::queue<T, boost::lockfree::capacity<kCap>>>>(
      "boost lockfree::queue", total, samples, 4);
#endif
}
