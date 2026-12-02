#include "lob/object_pool.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <set>

using lob::ObjectPool;

namespace {
struct alignas(64) Item {
  std::uint64_t a, b;
};
}

TEST(ObjectPool, AllocatesUpToCapacity) {
  ObjectPool<Item> pool(4);
  std::set<Item *> seen;
  for (int i = 0; i < 4; ++i) {
    Item *p = pool.allocate(Item{1, 2});
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->b, 2u);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % 64, 0u);
    EXPECT_EQ(pool.at(pool.indexOf(p)), p);
    seen.insert(p);
  }
  EXPECT_EQ(seen.size(), 4u);
  EXPECT_EQ(pool.size(), 4u);
  EXPECT_EQ(pool.allocate(), nullptr);
}

TEST(ObjectPool, ReusesMostRecentlyFreedSlot) {
  ObjectPool<Item> pool(8);
  Item *a = pool.allocate();
  Item *b = pool.allocate();
  pool.deallocate(a);
  pool.deallocate(b);
  EXPECT_EQ(pool.size(), 0u);
  EXPECT_EQ(pool.allocate(), b);
  EXPECT_EQ(pool.allocate(), a);
}
