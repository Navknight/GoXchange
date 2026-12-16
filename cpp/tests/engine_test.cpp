#include "lob/engine.hpp"
#include "workload.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <thread>
#include <vector>

using namespace lob;

namespace {
struct Recorder {
  std::vector<Event> *events;
  void onTrade(const Trade &t) {
    Event e;
    e.type = Event::Type::Trade;
    e.trade = t;
    events->push_back(e);
  }
};

std::vector<Event> runDirect(const std::vector<Command> &commands,
                             std::uint32_t maxOrders) {
  std::vector<Event> events;
  auto book =
      std::make_unique<OrderBook<Recorder>>(maxOrders, Recorder{&events});
  for (const Command &c : commands) {
    Event e;
    e.timestamp = c.timestamp;
    if (c.type == Command::Type::Submit)
      e.report = book->submit(c.order);
    else if (c.type == Command::Type::Cancel)
      e.report = book->cancel(c.id, c.order.trader);
    else
      e.report = book->modify(c.id, c.order.trader, c.newPrice, c.newQuantity);
    events.push_back(e);
  }
  return events;
}

}

TEST(Engine, MatchesSingleThreadedRun) {
  constexpr std::uint32_t kMaxOrders = 1u << 18;
  sim::WorkloadConfig cfg;
  cfg.ops = 300'000;
  cfg.traders = 20;
  std::vector<Command> commands =
      sim::toCommands(sim::generateWorkload(cfg), kMaxOrders);
  for (std::size_t i = 0; i < commands.size(); ++i)
    commands[i].timestamp = i;
  const std::vector<Event> expected = runDirect(commands, kMaxOrders);

  Engine<64, 64> engine(kMaxOrders);
  engine.start();
  std::thread gateway([&] {
    for (const Command &c : commands)
      while (!engine.trySend(c)) {
      }
  });

  std::vector<Event> got;
  got.reserve(expected.size());
  for (Event e; got.size() < expected.size();)
    if (engine.tryReceive(e))
      got.push_back(e);
  gateway.join();
  engine.stop();

  for (std::size_t i = 0; i < expected.size(); ++i) {
    const Event &a = got[i], &b = expected[i];
    ASSERT_EQ(a.type, b.type) << i;
    if (a.type == Event::Type::Trade) {
      ASSERT_EQ(a.trade.maker, b.trade.maker) << i;
      ASSERT_EQ(a.trade.taker, b.trade.taker) << i;
      ASSERT_EQ(a.trade.quantity, b.trade.quantity) << i;
    } else {
      ASSERT_EQ(a.timestamp, b.timestamp) << i;
      ASSERT_EQ(a.report.id, b.report.id) << i;
      ASSERT_EQ(a.report.status, b.report.status) << i;
      ASSERT_EQ(a.report.filled, b.report.filled) << i;
    }
  }
  Event extra;
  EXPECT_FALSE(engine.tryReceive(extra));
}

TEST(Engine, StopWithFullOutputQueue) {
  Engine<64, 4> engine(1024);
  engine.start();
  for (int i = 0; i < 16; ++i) {
    Command c;
    c.order = {1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 1};
    while (!engine.trySend(c)) {
    }
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  engine.stop();
}
