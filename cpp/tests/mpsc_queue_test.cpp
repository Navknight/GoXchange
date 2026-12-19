#include "lob/mpsc_queue.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <thread>
#include <vector>

using lob::MpscQueue;

TEST(MpscQueue, FifoFullAndEmpty) {
  MpscQueue<int, 4> q;
  int out = 0;
  EXPECT_FALSE(q.tryPop(out));
  for (int round = 0; round < 100; ++round) {
    for (int i = 0; i < 4; ++i)
      ASSERT_TRUE(q.tryPush(round * 4 + i));
    EXPECT_FALSE(q.tryPush(-1));
    for (int i = 0; i < 4; ++i) {
      ASSERT_TRUE(q.tryPop(out));
      ASSERT_EQ(out, round * 4 + i);
    }
    EXPECT_FALSE(q.tryPop(out));
  }
}

TEST(MpscQueue, FourProducers) {
  constexpr std::uint64_t kProducers = 4;
  constexpr std::uint64_t kPerProducer = 500'000;
  MpscQueue<std::uint64_t, 64> q;
  std::vector<std::thread> producers;
  for (std::uint64_t p = 0; p < kProducers; ++p)
    producers.emplace_back([&, p] {
      for (std::uint64_t i = 0; i < kPerProducer; ++i)
        while (!q.tryPush(p << 32 | i)) {
        }
    });

  std::vector<std::uint64_t> next(kProducers, 0);
  bool ordered = true;
  for (std::uint64_t got = 0, v; got < kProducers * kPerProducer;)
    if (q.tryPop(v)) {
      const std::uint64_t p = v >> 32;
      ordered &= p < kProducers && next[p]++ == (v & 0xffffffff);
      ++got;
    }
  for (auto &t : producers)
    t.join();
  EXPECT_TRUE(ordered);
  for (std::uint64_t p = 0; p < kProducers; ++p)
    EXPECT_EQ(next[p], kPerProducer);
}

namespace {

struct Item {
  std::uint64_t producer;
  std::uint64_t seq;
  std::uint64_t check;
};
constexpr std::uint64_t checkOf(std::uint64_t producer, std::uint64_t seq) {
  return (producer << 56 | seq) * 0x9e3779b97f4a7c15ull;
}

std::uint64_t stressItems() {
  const char *env = std::getenv("LOB_STRESS_ITEMS");
  return env ? std::strtoull(env, nullptr, 10) : 50'000'000;
}

// Every producer's items must arrive exactly once and in that producer's
// order; interleaving between producers is free.
} // namespace

TEST(MpscQueue, StressPerProducerOrder) {
  constexpr std::uint64_t kProducers = 4;
  const std::uint64_t each = stressItems() / kProducers;
  MpscQueue<Item, 1024> q;
  std::vector<std::thread> producers;
  for (std::uint64_t p = 0; p < kProducers; ++p)
    producers.emplace_back([&, p] {
      for (std::uint64_t i = 0; i < each; ++i)
        while (!q.tryPush(Item{p, i, checkOf(p, i)})) {
        }
    });
  std::vector<std::uint64_t> next(kProducers, 0);
  std::uint64_t bad = 0;
  for (std::uint64_t got = 0; got < kProducers * each;) {
    Item it;
    if (!q.tryPop(it))
      continue;
    ++got;
    if (it.producer >= kProducers || it.check != checkOf(it.producer, it.seq) ||
        it.seq != next[it.producer]) {
      ++bad;
      continue;
    }
    ++next[it.producer];
  }
  for (auto &t : producers)
    t.join();
  Item extra;
  EXPECT_FALSE(q.tryPop(extra));
  EXPECT_EQ(bad, 0u);
  for (std::uint64_t p = 0; p < kProducers; ++p)
    EXPECT_EQ(next[p], each);
}
