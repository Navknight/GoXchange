#include "lob/spsc_queue.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <thread>

using lob::SpscQueue;

TEST(SpscQueue, FifoFullAndEmpty) {
  SpscQueue<int, 4> q;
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

TEST(SpscQueue, TwoThreads) {
  constexpr std::uint64_t kCount = 2'000'000;
  SpscQueue<std::uint64_t, 64> q;
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < kCount; ++i)
      while (!q.tryPush(i)) {
      }
  });
  bool ordered = true;
  for (std::uint64_t expected = 0, v; expected < kCount;)
    if (q.tryPop(v))
      ordered &= v == expected++;
  producer.join();
  EXPECT_TRUE(ordered);
}

namespace {

// Items carry a check word derived from the sequence number, so a torn or
// stale slot read shows up as a bad item, not only as a gap.
struct Item {
  std::uint64_t seq;
  std::uint64_t check;
};
constexpr std::uint64_t checkOf(std::uint64_t seq) {
  return seq * 0x9e3779b97f4a7c15ull ^ 0xa5a5a5a5a5a5a5a5ull;
}

// LOB_STRESS_ITEMS overrides the item count (the sanitizer runs use fewer).
std::uint64_t stressItems() {
  const char *env = std::getenv("LOB_STRESS_ITEMS");
  return env ? std::strtoull(env, nullptr, 10) : 50'000'000;
}

// Consecutive sequence numbers with valid check words, and the exact count,
// mean every item arrived exactly once and in order.
} // namespace

TEST(SpscQueue, StressExactlyOnceInOrder) {
  const std::uint64_t count = stressItems();
  SpscQueue<Item, 1024> q;
  std::thread producer([&] {
    for (std::uint64_t i = 0; i < count; ++i)
      while (!q.tryPush(Item{i, checkOf(i)})) {
      }
  });
  std::uint64_t expected = 0, bad = 0;
  for (Item it; expected < count;)
    if (q.tryPop(it)) {
      bad += it.seq != expected || it.check != checkOf(it.seq);
      ++expected;
    }
  producer.join();
  Item extra;
  EXPECT_FALSE(q.tryPop(extra));
  EXPECT_EQ(bad, 0u);
  EXPECT_EQ(expected, count);
}
