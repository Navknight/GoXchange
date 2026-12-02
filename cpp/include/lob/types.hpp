#pragma once

#include <cstdint>
#include <limits>

namespace lob {
using Price = std::int64_t;
using Qty = std::int64_t;
using OrderId = std::uint64_t;
using TraderId = std::uint32_t;

inline constexpr OrderId kInvalidOrderId = 0;
inline constexpr Price kMaxPrice = std::numeric_limits<Price>::max();
inline constexpr Price kMinPrice = std::numeric_limits<Price>::min();

enum class Side : std::uint8_t { Buy, Sell };
enum class OrderType : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };

constexpr Side opposite(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}

struct OrderRequest {
  TraderId trader = 0;
  Side side = Side::Buy;
  OrderType type = OrderType::Limit;
  TimeInForce tif = TimeInForce::GTC;
  Price price = 0;
  Qty quantity = 0;
};

enum class OrderStatus : std::uint8_t { Rejected, Resting, Filled, Cancelled };

enum class Reason : std::uint8_t {
  None,
  InvalidQuantity,
  InvalidPrice,
  BookFull,
  UnknownOrder,
  NotOwner,
  InsufficientLiquidity,
  SelfTrade,
  Unfilled,
};

struct ExecutionReport {
  OrderId id = kInvalidOrderId;
  OrderStatus status = OrderStatus::Rejected;
  Reason reason = Reason::None;
  Qty filled = 0;
  Qty leaves = 0;
};

struct Trade {
  OrderId maker = kInvalidOrderId;
  OrderId taker = kInvalidOrderId;
  Price price = 0;
  Qty quantity = 0;
  Side takerSide = Side::Buy;
};

struct LevelView {
  Price price = 0;
  Qty quantity = 0;
  std::uint32_t orders = 0;
  bool operator==(const LevelView &) const = default;
};

struct NullListener {
  void onTrade(const Trade &) noexcept {}
};

}
