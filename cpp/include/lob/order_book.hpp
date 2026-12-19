#pragma once

#include "lob/object_pool.hpp"
#include "lob/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace lob {
struct Level;

struct alignas(64) Order {
  Order *prev;
  Order *next;
  Level *level;
  OrderId id;
  Price price;
  Qty quantity;
  Qty remaining;
  TraderId trader;
  Side side;
};
static_assert(sizeof(Order) == 64);

struct Level {
  Price price;
  Qty quantity;
  std::uint32_t count;
  Order *head;
  Order *tail;

  void pushBack(Order *o) noexcept {
    o->prev = tail;
    o->next = nullptr;
    o->level = this;
    (tail ? tail->next : head) = o;
    tail = o;
    quantity += o->remaining;
    ++count;
  }

  void remove(Order *o) noexcept {
    (o->prev ? o->prev->next : head) = o->next;
    (o->next ? o->next->prev : tail) = o->prev;
    quantity -= o->remaining;
    --count;
  }
};

template <Side S> class BookSide {
public:
  BookSide() {
    prices_.reserve(4096);
    levels_.reserve(4096);
  }

  bool empty() const noexcept { return levels_.empty(); }
  std::size_t depth() const noexcept { return levels_.size(); }
  Level *best() const noexcept { return levels_.back(); }
  Level *at(std::size_t rank) const noexcept {
    return levels_[levels_.size() - 1 - rank];
  }

  void popBest() noexcept {
    prices_.pop_back();
    levels_.pop_back();
  }

  Level *findOrCreate(Price price, ObjectPool<Level> &pool) {
    const std::size_t i = scan(price);
    if (i > 0 && prices_[i - 1] == price)
      return levels_[i - 1];
    Level *level = pool.allocate(Level{price, 0, 0, nullptr, nullptr});
    prices_.insert(prices_.begin() + static_cast<std::ptrdiff_t>(i), price);
    levels_.insert(levels_.begin() + static_cast<std::ptrdiff_t>(i), level);
    return level;
  }

  void erase(const Level *level) noexcept {
    if (levels_.back() == level)
      return popBest();
    const auto i = static_cast<std::ptrdiff_t>(scan(level->price)) - 1;
    prices_.erase(prices_.begin() + i);
    levels_.erase(levels_.begin() + i);
  }

private:
  static bool better(Price a, Price b) noexcept {
    return S == Side::Buy ? a > b : a < b;
  }

  std::size_t scan(Price price) const noexcept {
    std::size_t i = prices_.size();
    while (i > 0 && better(prices_[i - 1], price))
      --i;
    return i;
  }

  std::vector<Price> prices_;
  std::vector<Level *> levels_;
};

template <typename Listener = NullListener> class OrderBook {
public:
  explicit OrderBook(std::uint32_t maxOrders = 1u << 20, Listener listener = {})
      : orders_(maxOrders), levels_(maxOrders), generation_(maxOrders),
        listener_(std::move(listener)) {}

  OrderBook(const OrderBook &) = delete;
  OrderBook &operator=(const OrderBook &) = delete;

  ExecutionReport submit(const OrderRequest &req) {
    if (req.quantity <= 0)
      return rejected(kInvalidOrderId, Reason::InvalidQuantity);
    if (req.type == OrderType::Limit && req.price <= 0)
      return rejected(kInvalidOrderId, Reason::InvalidPrice);
    return req.side == Side::Buy ? submitAs<Side::Buy>(req)
                                 : submitAs<Side::Sell>(req);
  }

  ExecutionReport cancel(OrderId id, TraderId trader) {
    Order *o = lookup(id);
    if (!o)
      return rejected(id, Reason::UnknownOrder);
    if (o->trader != trader)
      return rejected(id, Reason::NotOwner);
    unlink(o);
    release(o);
    return {id, OrderStatus::Cancelled, Reason::None, 0, 0};
  }

  ExecutionReport modify(OrderId id, TraderId trader, Price newPrice,
                         Qty newQuantity) {
    Order *o = lookup(id);
    if (!o)
      return rejected(id, Reason::UnknownOrder);
    if (o->trader != trader)
      return rejected(id, Reason::NotOwner);
    if (newPrice < 0)
      return rejected(id, Reason::InvalidPrice);

    const Price price = newPrice > 0 ? newPrice : o->price;
    const Qty quantity = newQuantity > 0 ? newQuantity : o->quantity;
    const Qty traded = o->quantity - o->remaining;
    if (newQuantity < 0 || quantity < traded)
      return rejected(id, Reason::InvalidQuantity);
    const Qty remaining = quantity - traded;

    if (remaining == 0) {
      unlink(o);
      release(o);
      return {id, OrderStatus::Cancelled, Reason::None, 0, 0};
    }
    if (price == o->price && quantity <= o->quantity) {
      o->level->quantity -= o->remaining - remaining;
      o->remaining = remaining;
      o->quantity = quantity;
      return {id, OrderStatus::Resting, Reason::None, 0, remaining};
    }
    unlink(o);
    o->price = price;
    o->quantity = quantity;
    o->remaining = remaining;
    return o->side == Side::Buy ? execute<Side::Buy>(o, true)
                                : execute<Side::Sell>(o, true);
  }

  // Feed-handler hooks (used by itch::BookBuilder). A market-data feed reports
  // the exchange's book after the exchange has already matched, so a mirrored
  // add must rest as-is and never trade against the other side, and an
  // execution or partial cancel shrinks a resting order without moving it.

  // Rests a limit order at the back of its price level without matching.
  ExecutionReport rest(const OrderRequest &req) {
    if (req.quantity <= 0)
      return rejected(kInvalidOrderId, Reason::InvalidQuantity);
    if (req.price <= 0)
      return rejected(kInvalidOrderId, Reason::InvalidPrice);
    Order *o = acquire(req, req.price);
    if (!o)
      return rejected(kInvalidOrderId, Reason::BookFull);
    if (req.side == Side::Buy)
      bids_.findOrCreate(o->price, levels_)->pushBack(o);
    else
      asks_.findOrCreate(o->price, levels_)->pushBack(o);
    return {o->id, OrderStatus::Resting, Reason::None, 0, o->remaining};
  }

  // Takes `quantity` off a resting order in place (queue position kept) and
  // removes the order when nothing is left. Rejects more than what remains.
  ExecutionReport reduce(OrderId id, Qty quantity) {
    Order *o = lookup(id);
    if (!o)
      return rejected(id, Reason::UnknownOrder);
    if (quantity <= 0 || quantity > o->remaining)
      return rejected(id, Reason::InvalidQuantity);
    if (quantity == o->remaining) {
      unlink(o);
      release(o);
      return {id, OrderStatus::Cancelled, Reason::None, 0, 0};
    }
    o->remaining -= quantity;
    o->level->quantity -= quantity;
    return {id, OrderStatus::Resting, Reason::None, 0, o->remaining};
  }

  std::optional<Price> bestBid() const noexcept {
    return bids_.empty() ? std::nullopt : std::optional{bids_.best()->price};
  }
  std::optional<Price> bestAsk() const noexcept {
    return asks_.empty() ? std::nullopt : std::optional{asks_.best()->price};
  }

  const Order *find(OrderId id) const noexcept {
    return const_cast<OrderBook *>(this)->lookup(id);
  }

  std::size_t orderCount() const noexcept { return orders_.size(); }

  void snapshot(std::size_t depth, std::vector<LevelView> &bids,
                std::vector<LevelView> &asks) const {
    copyTop(bids_, depth, bids);
    copyTop(asks_, depth, asks);
  }

  Listener &listener() noexcept { return listener_; }

private:
  static ExecutionReport rejected(OrderId id, Reason reason) noexcept {
    return {id, OrderStatus::Rejected, reason, 0, 0};
  }

  template <Side S> auto &side() noexcept {
    if constexpr (S == Side::Buy)
      return bids_;
    else
      return asks_;
  }

  template <Side S> static bool crosses(Price limit, Price resting) noexcept {
    return S == Side::Buy ? limit >= resting : limit <= resting;
  }

  template <Side S> ExecutionReport submitAs(const OrderRequest &req) {
    const bool market = req.type == OrderType::Market;
    const Price limit =
        market ? (S == Side::Buy ? kMaxPrice : kMinPrice) : req.price;
    if (req.tif == TimeInForce::FOK &&
        !canFill<S>(req.trader, limit, req.quantity))
      return {kInvalidOrderId, OrderStatus::Cancelled,
              Reason::InsufficientLiquidity, 0, 0};

    Order *o = acquire(req, limit);
    if (!o)
      return rejected(kInvalidOrderId, Reason::BookFull);
    return execute<S>(o, !market && req.tif == TimeInForce::GTC);
  }

  template <Side S> ExecutionReport execute(Order *o, bool mayRest) {
    const Qty before = o->remaining;
    const bool selfTrade = match<S>(o);
    ExecutionReport r{o->id, OrderStatus::Filled, Reason::None,
                      before - o->remaining, 0};
    if (o->remaining == 0) {
      release(o);
    } else if (selfTrade || !mayRest) {
      r.status = OrderStatus::Cancelled;
      r.reason = selfTrade ? Reason::SelfTrade : Reason::Unfilled;
      release(o);
    } else {
      side<S>().findOrCreate(o->price, levels_)->pushBack(o);
      r.status = OrderStatus::Resting;
      r.leaves = o->remaining;
    }
    return r;
  }

  template <Side S> bool match(Order *taker) {
    auto &book = side<opposite(S)>();
    while (taker->remaining > 0 && !book.empty()) {
      Level *level = book.best();
      if (!crosses<S>(taker->price, level->price))
        break;
      for (Order *maker = level->head; maker && taker->remaining > 0;) {
        if (maker->trader == taker->trader)
          return true;
        const Qty qty = std::min(taker->remaining, maker->remaining);
        taker->remaining -= qty;
        maker->remaining -= qty;
        level->quantity -= qty;
        listener_.onTrade({maker->id, taker->id, level->price, qty, S});
        if (maker->remaining > 0)
          break;
        Order *next = maker->next;
        level->remove(maker);
        release(maker);
        maker = next;
      }
      if (level->count == 0) {
        book.popBest();
        levels_.deallocate(level);
      }
    }
    return false;
  }

  template <Side S> bool canFill(TraderId trader, Price limit, Qty quantity) {
    auto &book = side<opposite(S)>();
    for (std::size_t rank = 0; rank < book.depth(); ++rank) {
      const Level *level = book.at(rank);
      if (!crosses<S>(limit, level->price))
        return false;
      for (const Order *o = level->head; o; o = o->next) {
        if (o->trader == trader)
          return false;
        if ((quantity -= o->remaining) <= 0)
          return true;
      }
    }
    return false;
  }

  void unlink(Order *o) noexcept {
    Level *level = o->level;
    level->remove(o);
    if (level->count > 0)
      return;
    if (o->side == Side::Buy)
      bids_.erase(level);
    else
      asks_.erase(level);
    levels_.deallocate(level);
  }

  Order *acquire(const OrderRequest &req, Price price) noexcept {
    Order *o = orders_.allocate();
    if (!o)
      return nullptr;
    const std::uint32_t slot = orders_.indexOf(o);
    const std::uint64_t generation = ++generation_[slot];
    *o = Order{nullptr, nullptr,      nullptr,      generation << 32 | slot,
               price,   req.quantity, req.quantity, req.trader,
               req.side};
    return o;
  }

  void release(Order *o) noexcept {
    ++generation_[orders_.indexOf(o)];
    orders_.deallocate(o);
  }

  Order *lookup(OrderId id) noexcept {
    const auto slot = static_cast<std::uint32_t>(id);
    const auto generation = static_cast<std::uint32_t>(id >> 32);
    if (slot >= generation_.size() || generation % 2 == 0 ||
        generation_[slot] != generation)
      return nullptr;
    return orders_.at(slot);
  }

  template <typename Book>
  static void copyTop(const Book &book, std::size_t depth,
                      std::vector<LevelView> &out) {
    out.clear();
    for (std::size_t rank = 0; rank < std::min(depth, book.depth()); ++rank) {
      const Level *l = book.at(rank);
      out.push_back({l->price, l->quantity, l->count});
    }
  }

  ObjectPool<Order> orders_;
  ObjectPool<Level> levels_;
  std::vector<std::uint32_t> generation_;
  BookSide<Side::Buy> bids_;
  BookSide<Side::Sell> asks_;
  [[no_unique_address]] Listener listener_;
};

}
