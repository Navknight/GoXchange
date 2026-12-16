#include "lob/engine.hpp"
#include "lob/mpsc_queue.hpp"
#include "lob/spsc_queue.hpp"
#include "timing.hpp"

#if __has_include(<rigtorp/SPSCQueue.h>)
#include <rigtorp/SPSCQueue.h>
#define LOB_HAVE_RIGTORP 1
#endif

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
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
        while (!q.tryPush(i))
          cpuRelax();
    });
  pinThisThread(kConsumerCpu);
  while (ready.load() < producers)
    cpuRelax();
  const auto start = std::chrono::steady_clock::now();
  ready.fetch_add(1);
  std::uint64_t v = 0;
  for (std::uint64_t got = 0; got < each * producers;)
    if (q.tryPop(v))
      ++got;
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
      while (!q.tryPush(t))
        cpuRelax();
      const std::uint64_t until = t + 2000;
      while (bench::now() < until)
        cpuRelax();
    }
  });
  pinThisThread(kConsumerCpu);
  std::vector<std::uint64_t> ticks;
  ticks.reserve(samples);
  go.store(true, std::memory_order_release);
  for (std::uint64_t v; ticks.size() < samples;)
    if (q.tryPop(v))
      ticks.push_back(bench::now() - v);
  producer.join();
  return bench::summarize(ticks);
}

template <typename Q>
void run(const std::string &name, std::uint64_t total, std::uint64_t samples,
         int producers = 1) {
  const double mops = throughput<Q>(total, producers);
  std::printf("%-28s %8.1f Mops/s", name.c_str(), mops);
  if (producers == 1) {
    const bench::Summary s = latency<Q>(samples);
    std::printf("   latency ns: p50 %6.1f  p99 %6.1f  p99.9 %7.1f", s.p50,
                s.p99, s.p999);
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
  run<SpscQueue<T, kCap>>("SpscQueue", total, samples);
  run<UnpaddedSpsc<T, kCap>>("unpadded spsc", total, samples);
  run<MutexQueue<T, kCap>>("mutex+deque", total, samples);
#ifdef LOB_HAVE_RIGTORP
  run<RigtorpQueue<T, kCap>>("rigtorp SPSCQueue", total, samples);
#endif
  run<MpscQueue<T, kCap>>("MpscQueue 1P", total, samples);
  run<MpscQueue<T, kCap>>("MpscQueue 4P", total, samples, 4);
}
