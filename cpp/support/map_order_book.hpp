#pragma once

#include "lob/types.hpp"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lob::ref {
template <typename Listener = NullListener> class MapOrderBook {
public:
  explicit MapOrderBook(Listener listener = {})
      : listener_(std::move(listener)) {}

  ExecutionReport submit(const OrderRequest &req) {
    if (req.quantity <= 0)
      return rejected(kInvalidOrderId, Reason::InvalidQuantity);
    if (req.type == OrderType::Limit && req.price <= 0)
      return rejected(kInvalidOrderId, Reason::InvalidPrice);

    const bool market = req.type == OrderType::Market;
    const Price limit =
        market ? (req.side == Side::Buy ? kMaxPrice : kMinPrice) : req.price;

    if (req.tif == TimeInForce::FOK &&
        !canFill(req.side, req.trader, limit, req.quantity))
      return {kInvalidOrderId, OrderStatus::Cancelled,
              Reason::InsufficientLiquidity, 0, 0};

    Resting o{nextId_++, req.trader, req.quantity, req.quantity};
    return execute(req.side, o, limit, !market && req.tif == TimeInForce::GTC);
  }

  ExecutionReport cancel(OrderId id, TraderId trader) {
    auto it = index_.find(id);
    if (it == index_.end())
      return rejected(id, Reason::UnknownOrder);
    if (it->second.it->trader != trader)
      return rejected(id, Reason::NotOwner);
    unlink(it->second);
    index_.erase(it);
    return {id, OrderStatus::Cancelled, Reason::None, 0, 0};
  }

  ExecutionReport modify(OrderId id, TraderId trader, Price newPrice,
                         Qty newQuantity) {
    auto it = index_.find(id);
    if (it == index_.end())
      return rejected(id, Reason::UnknownOrder);
    const Location loc = it->second;
    Resting o = *loc.it;
    if (o.trader != trader)
      return rejected(id, Reason::NotOwner);
    if (newPrice < 0)
      return rejected(id, Reason::InvalidPrice);
    if (newQuantity < 0)
      return rejected(id, Reason::InvalidQuantity);

    const Price price = newPrice > 0 ? newPrice : loc.price;
    const Qty quantity = newQuantity > 0 ? newQuantity : o.quantity;
    const Qty traded = o.quantity - o.remaining;
    if (quantity < traded)
      return rejected(id, Reason::InvalidQuantity);
    const Qty remaining = quantity - traded;

    if (remaining == 0) {
      unlink(loc);
      index_.erase(it);
      return {id, OrderStatus::Cancelled, Reason::None, 0, 0};
    }
    if (price == loc.price && quantity <= o.quantity) {
      loc.it->remaining = remaining;
      loc.it->quantity = quantity;
      return {id, OrderStatus::Resting, Reason::None, 0, remaining};
    }

    unlink(loc);
    index_.erase(it);
    o.quantity = quantity;
    o.remaining = remaining;
    return execute(loc.side, o, price, true);
  }

  void snapshot(std::size_t depth, std::vector<LevelView> &bids,
                std::vector<LevelView> &asks) const {
    copyTop(bids_, depth, bids);
    copyTop(asks_, depth, asks);
  }

  std::size_t orderCount() const noexcept { return index_.size(); }
  Listener &listener() noexcept { return listener_; }

private:
  struct Resting {
    OrderId id;
    TraderId trader;
    Qty quantity;
    Qty remaining;
  };
  using Queue = std::list<Resting>;
  using Bids = std::map<Price, Queue, std::greater<>>;
  using Asks = std::map<Price, Queue, std::less<>>;
  struct Location {
    Side side;
    Price price;
    typename Queue::iterator it;
  };

  static ExecutionReport rejected(OrderId id, Reason reason) {
    return {id, OrderStatus::Rejected, reason, 0, 0};
  }

  ExecutionReport execute(Side side, Resting o, Price limit, bool mayRest) {
    const Qty before = o.remaining;
    const bool selfTrade = side == Side::Buy ? sweep(asks_, side, o, limit)
                                             : sweep(bids_, side, o, limit);
    ExecutionReport report{o.id, OrderStatus::Filled, Reason::None,
                           before - o.remaining, 0};
    if (o.remaining == 0)
      return report;
    if (selfTrade || !mayRest) {
      report.status = OrderStatus::Cancelled;
      report.reason = selfTrade ? Reason::SelfTrade : Reason::Unfilled;
      return report;
    }
    Queue &queue = side == Side::Buy ? bids_[limit] : asks_[limit];
    queue.push_back(o);
    index_[o.id] = Location{side, limit, std::prev(queue.end())};
    report.status = OrderStatus::Resting;
    report.leaves = o.remaining;
    return report;
  }

  template <typename Book>
  bool sweep(Book &book, Side takerSide, Resting &taker, Price limit) {
    while (taker.remaining > 0 && !book.empty()) {
      auto level = book.begin();
      const bool crosses = takerSide == Side::Buy ? limit >= level->first
                                                  : limit <= level->first;
      if (!crosses)
        break;
      Queue &queue = level->second;
      while (!queue.empty() && taker.remaining > 0) {
        Resting &maker = queue.front();
        if (maker.trader == taker.trader)
          return true;
        const Qty qty = std::min(taker.remaining, maker.remaining);
        taker.remaining -= qty;
        maker.remaining -= qty;
        listener_.onTrade(
            Trade{maker.id, taker.id, level->first, qty, takerSide});
        if (maker.remaining == 0) {
          index_.erase(maker.id);
          queue.pop_front();
        }
      }
      if (queue.empty())
        book.erase(level);
    }
    return false;
  }

  bool canFill(Side side, TraderId trader, Price limit, Qty quantity) const {
    auto walk = [&](const auto &book) {
      for (const auto &[price, queue] : book) {
        if (side == Side::Buy ? limit < price : limit > price)
          return false;
        for (const Resting &o : queue) {
          if (o.trader == trader)
            return false;
          quantity -= o.remaining;
          if (quantity <= 0)
            return true;
        }
      }
      return false;
    };
    return side == Side::Buy ? walk(asks_) : walk(bids_);
  }

  void unlink(const Location &loc) {
    auto erase = [&](auto &book) {
      auto level = book.find(loc.price);
      level->second.erase(loc.it);
      if (level->second.empty())
        book.erase(level);
    };
    if (loc.side == Side::Buy)
      erase(bids_);
    else
      erase(asks_);
  }

  template <typename Book>
  static void copyTop(const Book &book, std::size_t depth,
                      std::vector<LevelView> &out) {
    out.clear();
    for (const auto &[price, queue] : book) {
      if (out.size() == depth)
        break;
      Qty total = 0;
      for (const Resting &o : queue)
        total += o.remaining;
      out.push_back({price, total, static_cast<std::uint32_t>(queue.size())});
    }
  }

  Bids bids_;
  Asks asks_;
  std::unordered_map<OrderId, Location> index_;
  OrderId nextId_ = 1;
  Listener listener_;
};

}
