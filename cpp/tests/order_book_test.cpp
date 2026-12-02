#include "lob/order_book.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <vector>

using namespace lob;

namespace {
struct Recorder {
  std::vector<Trade> *trades;
  void onTrade(const Trade &t) { trades->push_back(t); }
};

class BookTest : public ::testing::Test {
protected:
  std::vector<Trade> trades;
  OrderBook<Recorder> book{1024, Recorder{&trades}};

  ExecutionReport limit(TraderId trader, Side side, Price price, Qty qty,
                        TimeInForce tif = TimeInForce::GTC) {
    return book.submit({trader, side, OrderType::Limit, tif, price, qty});
  }

  ExecutionReport market(TraderId trader, Side side, Qty qty) {
    return book.submit(
        {trader, side, OrderType::Market, TimeInForce::IOC, 0, qty});
  }

  OrderId rest(TraderId trader, Side side, Price price, Qty qty) {
    const ExecutionReport r = limit(trader, side, price, qty);
    EXPECT_EQ(r.status, OrderStatus::Resting);
    return r.id;
  }

  std::vector<LevelView> bids(std::size_t depth = 100) {
    std::vector<LevelView> b, a;
    book.snapshot(depth, b, a);
    return b;
  }

  std::vector<LevelView> asks(std::size_t depth = 100) {
    std::vector<LevelView> b, a;
    book.snapshot(depth, b, a);
    return a;
  }

  void seedAsks() {
    rest(1, Side::Sell, 100, 10);
    rest(1, Side::Sell, 101, 5);
    rest(1, Side::Sell, 102, 3);
  }
};

}

TEST_F(BookTest, LimitOrderRestsWhenNothingCrosses) {
  const ExecutionReport r = limit(7, Side::Buy, 100, 10);

  EXPECT_EQ(r.status, OrderStatus::Resting);
  EXPECT_NE(r.id, kInvalidOrderId);
  EXPECT_EQ(r.filled, 0);
  EXPECT_EQ(r.leaves, 10);
  EXPECT_EQ(book.bestBid(), 100);
  EXPECT_FALSE(book.bestAsk().has_value());

  const Order *o = book.find(r.id);
  ASSERT_NE(o, nullptr);
  EXPECT_EQ(o->trader, 7u);
  EXPECT_EQ(o->price, 100);
  EXPECT_EQ(o->remaining, 10);
  EXPECT_TRUE(trades.empty());
}

TEST_F(BookTest, FullMatchRemovesLevel) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 100, 10);

  EXPECT_EQ(r.status, OrderStatus::Filled);
  EXPECT_EQ(r.filled, 10);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].price, 100);
  EXPECT_EQ(trades[0].quantity, 10);
  EXPECT_EQ(trades[0].taker, r.id);
  EXPECT_EQ(trades[0].takerSide, Side::Buy);
  EXPECT_EQ(book.bestAsk(), 101);
  EXPECT_EQ(asks().size(), 2u);
}

TEST_F(BookTest, IncomingLargerStopsAtItsLimitAndRests) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 100, 100);

  EXPECT_EQ(r.status, OrderStatus::Resting);
  EXPECT_EQ(r.filled, 10);
  EXPECT_EQ(r.leaves, 90);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(book.bestBid(), 100);
  EXPECT_EQ(book.bestAsk(), 101);
}

TEST_F(BookTest, IncomingSmallerPartiallyFillsMaker) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 100, 4);

  EXPECT_EQ(r.status, OrderStatus::Filled);
  EXPECT_EQ(asks(1), (std::vector<LevelView>{{100, 6, 1}}));
}

TEST_F(BookTest, SweepsLevelsAtEachMakersPrice) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 102, 18);

  EXPECT_EQ(r.status, OrderStatus::Filled);
  EXPECT_EQ(r.filled, 18);
  ASSERT_EQ(trades.size(), 3u);
  EXPECT_EQ(trades[0].price, 100);
  EXPECT_EQ(trades[1].price, 101);
  EXPECT_EQ(trades[2].price, 102);
  EXPECT_FALSE(book.bestAsk().has_value());
  EXPECT_EQ(book.orderCount(), 0u);
}

TEST_F(BookTest, SellSideMatchesBidsBestFirst) {
  rest(1, Side::Buy, 99, 5);
  rest(1, Side::Buy, 101, 5);
  rest(1, Side::Buy, 100, 5);

  const ExecutionReport r = limit(2, Side::Sell, 100, 12);

  EXPECT_EQ(r.status, OrderStatus::Resting);
  EXPECT_EQ(r.filled, 10);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].price, 101);
  EXPECT_EQ(trades[1].price, 100);
  EXPECT_EQ(trades[0].takerSide, Side::Sell);
  EXPECT_EQ(book.bestBid(), 99);
  EXPECT_EQ(book.bestAsk(), 100);
}

TEST_F(BookTest, TimePriorityWithinALevel) {
  const OrderId a = rest(1, Side::Sell, 100, 10);
  const OrderId b = rest(2, Side::Sell, 100, 10);
  const OrderId c = rest(3, Side::Sell, 100, 10);

  limit(4, Side::Buy, 100, 15);

  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].maker, a);
  EXPECT_EQ(trades[0].quantity, 10);
  EXPECT_EQ(trades[1].maker, b);
  EXPECT_EQ(trades[1].quantity, 5);
  EXPECT_EQ(book.find(a), nullptr);
  EXPECT_EQ(book.find(b)->remaining, 5);
  EXPECT_EQ(book.find(c)->remaining, 10);
  EXPECT_EQ(asks(), (std::vector<LevelView>{{100, 15, 2}}));
}

TEST_F(BookTest, MarketOrderSweepsAndDropsTheRemainder) {
  seedAsks();
  const ExecutionReport r = market(2, Side::Buy, 25);

  EXPECT_EQ(r.status, OrderStatus::Cancelled);
  EXPECT_EQ(r.reason, Reason::Unfilled);
  EXPECT_EQ(r.filled, 18);
  EXPECT_EQ(trades.size(), 3u);
  EXPECT_FALSE(book.bestAsk().has_value());
  EXPECT_FALSE(book.bestBid().has_value());
  EXPECT_EQ(book.orderCount(), 0u);
}

TEST_F(BookTest, MarketSellIntoBids) {
  rest(1, Side::Buy, 100, 5);
  const ExecutionReport r = market(2, Side::Sell, 5);
  EXPECT_EQ(r.status, OrderStatus::Filled);
  EXPECT_FALSE(book.bestBid().has_value());
}

TEST_F(BookTest, MarketOrderOnEmptyBookIsCancelled) {
  const ExecutionReport r = market(2, Side::Buy, 5);
  EXPECT_EQ(r.status, OrderStatus::Cancelled);
  EXPECT_EQ(r.reason, Reason::Unfilled);
  EXPECT_EQ(r.filled, 0);
  EXPECT_EQ(book.orderCount(), 0u);
}

TEST_F(BookTest, IocNeverRests) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 100, 20, TimeInForce::IOC);

  EXPECT_EQ(r.status, OrderStatus::Cancelled);
  EXPECT_EQ(r.reason, Reason::Unfilled);
  EXPECT_EQ(r.filled, 10);
  EXPECT_FALSE(book.bestBid().has_value());
}

TEST_F(BookTest, IocFullyFilledReportsFilled) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 101, 15, TimeInForce::IOC);
  EXPECT_EQ(r.status, OrderStatus::Filled);
  EXPECT_EQ(r.filled, 15);
}

TEST_F(BookTest, FokWithoutEnoughLiquidityDoesNothing) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 100, 20, TimeInForce::FOK);

  EXPECT_EQ(r.status, OrderStatus::Cancelled);
  EXPECT_EQ(r.reason, Reason::InsufficientLiquidity);
  EXPECT_EQ(r.id, kInvalidOrderId);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(asks(1), (std::vector<LevelView>{{100, 10, 1}}));
}

TEST_F(BookTest, FokFillsAcrossLevels) {
  seedAsks();
  const ExecutionReport r = limit(2, Side::Buy, 101, 15, TimeInForce::FOK);

  EXPECT_EQ(r.status, OrderStatus::Filled);
  EXPECT_EQ(r.filled, 15);
  EXPECT_EQ(trades.size(), 2u);
  EXPECT_EQ(book.bestAsk(), 102);
}

TEST_F(BookTest, FokCountsOnlyLiquidityAheadOfItsOwnOrders) {
  rest(1, Side::Sell, 100, 5);
  rest(2, Side::Sell, 100, 50);
  rest(1, Side::Sell, 100, 50);

  const ExecutionReport r = limit(2, Side::Buy, 100, 10, TimeInForce::FOK);
  EXPECT_EQ(r.reason, Reason::InsufficientLiquidity);
  EXPECT_TRUE(trades.empty());
}

TEST_F(BookTest, MarketFokRespectsFillOrKill) {
  seedAsks();
  const ExecutionReport r =
      book.submit({2, Side::Buy, OrderType::Market, TimeInForce::FOK, 0, 100});
  EXPECT_EQ(r.reason, Reason::InsufficientLiquidity);
  EXPECT_TRUE(trades.empty());
}

TEST_F(BookTest, RejectsInvalidOrders) {
  EXPECT_EQ(limit(1, Side::Buy, 100, 0).reason, Reason::InvalidQuantity);
  EXPECT_EQ(limit(1, Side::Buy, 100, -5).reason, Reason::InvalidQuantity);
  EXPECT_EQ(limit(1, Side::Buy, 0, 10).reason, Reason::InvalidPrice);
  EXPECT_EQ(limit(1, Side::Sell, -1, 10).reason, Reason::InvalidPrice);
  EXPECT_EQ(limit(1, Side::Buy, 0, 10).status, OrderStatus::Rejected);
  EXPECT_EQ(book.orderCount(), 0u);
}

TEST(BookCapacity, RejectsWhenPoolIsFullAndRecovers) {
  OrderBook<> book{2};
  const OrderRequest bid{1,   Side::Buy, OrderType::Limit, TimeInForce::GTC,
                         100, 1};
  const ExecutionReport a = book.submit(bid);
  ASSERT_EQ(a.status, OrderStatus::Resting);
  ASSERT_EQ(book.submit(bid).status, OrderStatus::Resting);

  const ExecutionReport full = book.submit(bid);
  EXPECT_EQ(full.status, OrderStatus::Rejected);
  EXPECT_EQ(full.reason, Reason::BookFull);

  book.cancel(a.id, 1);
  EXPECT_EQ(book.submit(bid).status, OrderStatus::Resting);
}

TEST_F(BookTest, CancelRemovesOrderAndEmptyLevel) {
  const OrderId id = rest(1, Side::Buy, 100, 10);
  const ExecutionReport r = book.cancel(id, 1);

  EXPECT_EQ(r.status, OrderStatus::Cancelled);
  EXPECT_EQ(book.find(id), nullptr);
  EXPECT_FALSE(book.bestBid().has_value());
  EXPECT_EQ(book.cancel(id, 1).reason, Reason::UnknownOrder);
}

TEST_F(BookTest, CancelFromMiddleOfQueueKeepsTheRest) {
  const OrderId a = rest(1, Side::Buy, 100, 1);
  const OrderId b = rest(2, Side::Buy, 100, 2);
  const OrderId c = rest(3, Side::Buy, 100, 3);

  book.cancel(b, 2);
  EXPECT_EQ(bids(), (std::vector<LevelView>{{100, 4, 2}}));

  limit(9, Side::Sell, 100, 4);
  ASSERT_EQ(trades.size(), 2u);
  EXPECT_EQ(trades[0].maker, a);
  EXPECT_EQ(trades[1].maker, c);
}

TEST_F(BookTest, CancelOfLevelBelowTheTop) {
  rest(1, Side::Buy, 100, 1);
  const OrderId deep = rest(1, Side::Buy, 98, 1);
  rest(1, Side::Buy, 99, 1);

  book.cancel(deep, 1);
  EXPECT_EQ(bids(), (std::vector<LevelView>{{100, 1, 1}, {99, 1, 1}}));
}

TEST_F(BookTest, CancelByAnotherTraderIsRefused) {
  const OrderId id = rest(1, Side::Buy, 100, 10);
  EXPECT_EQ(book.cancel(id, 2).reason, Reason::NotOwner);
  EXPECT_NE(book.find(id), nullptr);
}

TEST_F(BookTest, StaleIdNeverMatchesAReusedSlot) {
  const OrderId first = rest(1, Side::Buy, 100, 10);
  book.cancel(first, 1);
  const OrderId second = rest(1, Side::Buy, 100, 10);

  EXPECT_NE(first, second);
  EXPECT_EQ(static_cast<std::uint32_t>(first),
            static_cast<std::uint32_t>(second));
  EXPECT_EQ(book.cancel(first, 1).reason, Reason::UnknownOrder);
  EXPECT_NE(book.find(second), nullptr);
}

TEST_F(BookTest, ForgedIdsAreUnknown) {
  rest(1, Side::Buy, 100, 10);
  EXPECT_EQ(book.cancel(kInvalidOrderId, 1).reason, Reason::UnknownOrder);
  EXPECT_EQ(book.cancel((std::uint64_t{1} << 32) | 5000, 1).reason,
            Reason::UnknownOrder);
  EXPECT_EQ(book.cancel(std::uint64_t{2} << 32, 1).reason,
            Reason::UnknownOrder);
  EXPECT_EQ(book.cancel(std::uint64_t{3} << 32, 1).reason,
            Reason::UnknownOrder);
}

TEST_F(BookTest, FilledOrdersCannotBeCancelled) {
  const OrderId maker = rest(1, Side::Sell, 100, 10);
  limit(2, Side::Buy, 100, 10);
  EXPECT_EQ(book.cancel(maker, 1).reason, Reason::UnknownOrder);
}

TEST_F(BookTest, ModifyPriceKeepsIdAndTradedQuantity) {
  rest(1, Side::Sell, 100, 100);
  const ExecutionReport buy = limit(2, Side::Buy, 100, 110);
  ASSERT_EQ(buy.leaves, 10);

  const ExecutionReport r = book.modify(buy.id, 2, 99, 0);

  EXPECT_EQ(r.status, OrderStatus::Resting);
  const Order *o = book.find(buy.id);
  ASSERT_NE(o, nullptr);
  EXPECT_EQ(o->price, 99);
  EXPECT_EQ(o->quantity, 110);
  EXPECT_EQ(o->remaining, 10);
  EXPECT_EQ(bids(), (std::vector<LevelView>{{99, 10, 1}}));
}

TEST_F(BookTest, ModifyQuantityDownKeepsPriority) {
  const OrderId a = rest(1, Side::Buy, 100, 100);
  rest(2, Side::Buy, 100, 100);

  const ExecutionReport r = book.modify(a, 1, 0, 50);
  EXPECT_EQ(r.status, OrderStatus::Resting);
  EXPECT_EQ(r.leaves, 50);
  EXPECT_EQ(bids(), (std::vector<LevelView>{{100, 150, 2}}));

  limit(3, Side::Sell, 100, 50);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].maker, a);
}

TEST_F(BookTest, ModifyQuantityUpLosesPriority) {
  const OrderId a = rest(1, Side::Buy, 100, 100);
  const OrderId b = rest(2, Side::Buy, 100, 100);

  book.modify(a, 1, 100, 150);
  EXPECT_EQ(book.find(a)->remaining, 150);

  limit(3, Side::Sell, 100, 50);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].maker, b);
}

TEST_F(BookTest, ModifyIntoTheSpreadTrades) {
  const OrderId bid = rest(1, Side::Buy, 99, 10);
  rest(2, Side::Sell, 100, 4);

  const ExecutionReport r = book.modify(bid, 1, 100, 0);

  EXPECT_EQ(r.status, OrderStatus::Resting);
  EXPECT_EQ(r.filled, 4);
  EXPECT_EQ(r.leaves, 6);
  EXPECT_EQ(r.id, bid);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].taker, bid);
  EXPECT_EQ(book.bestBid(), 100);
  EXPECT_FALSE(book.bestAsk().has_value());
}

TEST_F(BookTest, ModifyDownToTradedQuantityCompletesTheOrder) {
  const OrderId bid = rest(1, Side::Buy, 100, 100);
  limit(2, Side::Sell, 100, 40);

  EXPECT_EQ(book.modify(bid, 1, 0, 30).reason, Reason::InvalidQuantity);
  EXPECT_EQ(book.find(bid)->remaining, 60);

  const ExecutionReport r = book.modify(bid, 1, 0, 40);
  EXPECT_EQ(r.status, OrderStatus::Cancelled);
  EXPECT_EQ(book.find(bid), nullptr);
  EXPECT_FALSE(book.bestBid().has_value());
}

TEST_F(BookTest, ModifyByAnotherTraderChangesNothing) {
  const OrderId id = rest(1, Side::Buy, 100, 100);
  EXPECT_EQ(book.modify(id, 2, 100, 90).reason, Reason::NotOwner);
  EXPECT_EQ(book.find(id)->remaining, 100);
}

TEST_F(BookTest, ModifyRejectsNegativeValues) {
  const OrderId id = rest(1, Side::Buy, 100, 100);
  EXPECT_EQ(book.modify(id, 1, -1, 0).reason, Reason::InvalidPrice);
  EXPECT_EQ(book.modify(id, 1, 0, -1).reason, Reason::InvalidQuantity);
  EXPECT_EQ(book.modify(12345, 1, 0, 1).reason, Reason::UnknownOrder);
}

TEST_F(BookTest, SelfTradeCancelsTheIncomingOrder) {
  rest(2, Side::Buy, 100, 100);
  const ExecutionReport r = limit(2, Side::Sell, 100, 10);

  EXPECT_EQ(r.status, OrderStatus::Cancelled);
  EXPECT_EQ(r.reason, Reason::SelfTrade);
  EXPECT_EQ(r.filled, 0);
  EXPECT_TRUE(trades.empty());
  EXPECT_EQ(bids(), (std::vector<LevelView>{{100, 100, 1}}));
  EXPECT_FALSE(book.bestAsk().has_value());
}

TEST_F(BookTest, SelfTradeKeepsTradesDoneBeforeIt) {
  rest(1, Side::Buy, 100, 10);
  rest(2, Side::Buy, 100, 90);

  const ExecutionReport r = limit(2, Side::Sell, 100, 50);

  EXPECT_EQ(r.reason, Reason::SelfTrade);
  EXPECT_EQ(r.filled, 10);
  ASSERT_EQ(trades.size(), 1u);
  EXPECT_EQ(trades[0].quantity, 10);
  EXPECT_EQ(bids(), (std::vector<LevelView>{{100, 90, 1}}));
  EXPECT_FALSE(book.bestAsk().has_value());
}

TEST_F(BookTest, SnapshotAggregatesAndSortsBestFirst) {
  rest(1, Side::Buy, 100, 10);
  rest(2, Side::Buy, 100, 5);
  rest(3, Side::Buy, 99, 20);
  rest(4, Side::Sell, 101, 7);
  rest(5, Side::Sell, 102, 3);

  EXPECT_EQ(bids(), (std::vector<LevelView>{{100, 15, 2}, {99, 20, 1}}));
  EXPECT_EQ(asks(), (std::vector<LevelView>{{101, 7, 1}, {102, 3, 1}}));
}

TEST_F(BookTest, SnapshotClampsEachSideIndependently) {
  rest(1, Side::Buy, 100, 10);
  rest(2, Side::Sell, 101, 1);
  rest(2, Side::Sell, 102, 1);
  rest(2, Side::Sell, 103, 1);

  EXPECT_EQ(bids(10).size(), 1u);
  EXPECT_EQ(asks(10).size(), 3u);
  EXPECT_EQ(asks(2).size(), 2u);
  EXPECT_EQ(asks(0).size(), 0u);
}

TEST_F(BookTest, LevelsStaySortedUnderRandomInsertsAndCancels) {
  std::mt19937 rng(7);
  std::vector<OrderId> ids;
  for (int i = 0; i < 300; ++i) {
    const Price p = 1000 - static_cast<Price>(rng() % 200);
    ids.push_back(rest(1, Side::Buy, p, 1));
  }
  std::shuffle(ids.begin(), ids.end(), rng);
  for (std::size_t i = 0; i < ids.size() / 2; ++i)
    book.cancel(ids[i], 1);

  const std::vector<LevelView> b = bids(1000);
  ASSERT_FALSE(b.empty());
  Qty total = 0;
  for (std::size_t i = 0; i < b.size(); ++i) {
    if (i > 0) {
      EXPECT_GT(b[i - 1].price, b[i].price);
    }
    total += b[i].quantity;
  }
  EXPECT_EQ(total, 150);
  EXPECT_EQ(book.bestBid(), b.front().price);
}
