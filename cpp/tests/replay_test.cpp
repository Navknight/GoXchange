#include "replay.hpp"

#include <gtest/gtest.h>

#include <sstream>

using namespace lob;
using namespace lob::sim;

TEST(Replay, LevelUpdatesBecomeCancelAndResubmit) {
  std::istringstream in("S B 100 5\n"
                        "S A 110 5\n"
                        "L B 100 2\n"  // total changes: cancel + submit
                        "L A 110 0\n"  // level gone: cancel
                        "L B 100 2\n"  // unchanged: nothing
                        "T A 100 1\n"); // taker sells into the bid
  const Replay r = loadReplay(in);

  EXPECT_EQ(r.warm, 2u);
  EXPECT_EQ(r.levels, 2u);
  EXPECT_EQ(r.trades, 1u);
  ASSERT_EQ(r.ops.size(), 6u);
  EXPECT_EQ(r.ops[2].kind, Op::Kind::Cancel);
  EXPECT_EQ(r.ops[2].target, 0u);
  EXPECT_EQ(r.ops[3].kind, Op::Kind::Submit);
  EXPECT_EQ(r.ops[3].order.quantity, 2);
  EXPECT_EQ(r.ops[4].kind, Op::Kind::Cancel);
  EXPECT_EQ(r.ops[4].target, 1u);
  EXPECT_EQ(r.ops[5].order.tif, TimeInForce::IOC);
}

TEST(Replay, DropsCancelOfOrderATradeConsumed) {
  std::istringstream in("S B 100 5\n"
                        "T A 100 5\n"  // fully fills the snapshot bid
                        "L B 100 0\n"); // cancel would be rejected: dropped
  const Replay r = loadReplay(in);
  EXPECT_EQ(r.ops.size(), 2u);
}
