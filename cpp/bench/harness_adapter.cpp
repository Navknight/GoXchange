#include "lob/order_book.hpp"
#include "matching_engine_api.h"

#include <immintrin.h>

#include <memory>
#include <vector>

using namespace lob;

namespace {
const me_transport_t *transport = nullptr;
void *sink = nullptr;
std::vector<OrderId> toBook;
std::vector<std::uint64_t> toHarness;
std::uint64_t seq = 0;
std::uint64_t taker = 0;
Side takerSide = Side::Buy;

void push(const me_report_t &r) {
  while (!transport->push(sink, &r))
    _mm_pause();
}

void ack(std::uint8_t type, std::uint64_t id, Side side, Price price,
         Qty quantity) {
  me_report_t r{};
  r.type = type;
  r.side = static_cast<std::uint8_t>(side);
  r.sequence_number = seq;
  r.order_id = id;
  r.price_ticks = price;
  r.quantity = static_cast<std::uint32_t>(quantity);
  push(r);
}

struct Reporter {
  void onTrade(const Trade &t) noexcept {
    me_report_t r{};
    r.type = ME_TRADE;
    r.side = static_cast<std::uint8_t>(takerSide);
    r.sequence_number = seq;
    r.order_id = taker;
    r.price_ticks = t.price;
    r.quantity = static_cast<std::uint32_t>(t.quantity);
    r.maker_order_id = toHarness[static_cast<std::uint32_t>(t.maker)];
    r.taker_order_id = taker;
    push(r);
  }
};

std::unique_ptr<OrderBook<Reporter>> book;

void track(std::uint64_t id, OrderId bookId) {
  toBook[id] = bookId;
  toHarness[static_cast<std::uint32_t>(bookId)] = id;
}

const Order *resting(std::uint64_t id) {
  return id < toBook.size() ? book->find(toBook[id]) : nullptr;
}

Side sideOf(std::uint8_t s) { return s == 0 ? Side::Buy : Side::Sell; }
}

extern "C" {
void engine_init(std::uint64_t, const me_transport_t *t, void *s) {
  constexpr std::uint32_t kMaxOrders = 1u << 20;
  transport = t;
  sink = s;
  book = std::make_unique<OrderBook<Reporter>>(kMaxOrders);
  toBook.assign(1u << 21, kInvalidOrderId);
  toHarness.assign(kMaxOrders, 0);
}

void engine_shutdown() { book.reset(); }

void engine_flush() {}

void engine_on_new_order(const new_order_t *o) {
  seq = o->sequence_number;
  taker = o->order_id;
  takerSide = sideOf(o->side);
  if (taker >= toBook.size())
    toBook.resize(taker * 2, kInvalidOrderId);
  ack(ME_ORDER_ACK, taker, takerSide, o->price_ticks, o->quantity);

  const auto r = book->submit({static_cast<TraderId>(taker), takerSide,
                               OrderType::Limit,
                               o->ioc ? TimeInForce::IOC : TimeInForce::GTC,
                               o->price_ticks, o->quantity});
  if (r.status == OrderStatus::Resting)
    track(taker, r.id);
  else if (r.status == OrderStatus::Cancelled)
    ack(ME_CANCEL_ACK, taker, takerSide, o->price_ticks, 0);
}

void engine_on_cancel(const cancel_t *c) {
  seq = c->sequence_number;
  const Order *o = resting(c->order_id);
  if (!o)
    return ack(ME_CANCEL_REJECT, c->order_id, Side::Buy, 0, 0);
  const Side side = o->side;
  const Price price = o->price;
  book->cancel(o->id, o->trader);
  ack(ME_CANCEL_ACK, c->order_id, side, price, 0);
}

void engine_on_modify(const modify_t *m) {
  seq = m->sequence_number;
  taker = m->order_id;
  takerSide = sideOf(m->side);
  const Order *o = resting(taker);
  if (!o)
    return ack(ME_MODIFY_REJECT, taker, Side::Buy, 0, 0);
  const Qty traded = o->quantity - o->remaining;
  const auto r = book->modify(o->id, o->trader, m->new_price_ticks,
                              m->new_quantity + traded);
  if (r.status == OrderStatus::Resting)
    track(taker, r.id);
  ack(ME_MODIFY_ACK, taker, takerSide, m->new_price_ticks, m->new_quantity);
}

void engine_on_batch(const me_msg_t *msgs, std::uint32_t n) {
  for (std::uint32_t i = 0; i < n; ++i) {
    const me_msg_t &m = msgs[i];
    if (m.type == 0)
      engine_on_new_order(&m.no);
    else if (m.type == 1)
      engine_on_cancel(&m.c);
    else
      engine_on_modify(&m.md);
  }
}

std::int64_t engine_query_best_bid() {
  return book->bestBid().value_or(INT64_MIN);
}

std::int64_t engine_query_best_ask() {
  return book->bestAsk().value_or(INT64_MAX);
}

std::uint64_t engine_query_depth_at(std::int64_t price, std::uint8_t side) {
  std::vector<LevelView> bids, asks;
  book->snapshot(SIZE_MAX, bids, asks);
  for (const LevelView &l : side == 0 ? bids : asks)
    if (l.price == price)
      return static_cast<std::uint64_t>(l.quantity);
  return 0;
}
}
