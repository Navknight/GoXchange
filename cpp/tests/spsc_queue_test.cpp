#include "lob/spsc_queue.hpp"

#include <gtest/gtest.h>

#include <cstdint>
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
