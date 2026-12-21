// Account logic and matcher together, inline: the OUCH order lifecycle
// (accept, execute, cancel, replace, reject), UserRefNum rules and the kill
// switch.

#include "gw_inline.hpp"

#include <gtest/gtest.h>

using namespace gw;

namespace {
constexpr std::uint64_t P = 190'0000; // AAPL reference, $190

Inline make(RiskLimits l = {}) {
  std::vector<Account::Config> cfgs(2);
  cfgs[0].username = "TRADER";
  cfgs[1].username = "MAKER";
  for (auto &c : cfgs) {
    c.limits = l;
    c.maxOrders = 1024;
    c.journalSlots = 4096;
  }
  return Inline({{"AAPL", P}, {"MSFT", 420'0000}}, cfgs, 4096);
}

constexpr std::uint16_t T = 0, M = 1; // trader, maker

std::string types(const std::vector<ouch::Response> &rs) {
  std::string s;
  for (const auto &r : rs)
    s += r.type;
  return s;
}
} // namespace

TEST(Session, AcceptedEchoesTheOrder) {
  Inline ex = make();
  ex.enter(T, 1, 'B', 100, "AAPL", P);
  const auto rs = ex.responses(T);
  ASSERT_EQ(types(rs), "A");
  EXPECT_EQ(rs[0].userRef, 1u);
  EXPECT_EQ(rs[0].side, 'B');
  EXPECT_EQ(rs[0].quantity, 100u);
  EXPECT_EQ(rs[0].price, P);
  EXPECT_EQ(rs[0].symbol, symbolKey("AAPL"));
  EXPECT_EQ(rs[0].state, 'L');
  EXPECT_NE(rs[0].orderRef, 0u);
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 100);
}

TEST(Session, CrossingOrderExecutesBothSides) {
  Inline ex = make();
  ex.enter(M, 1, 'S', 300, "AAPL", P);
  ex.responses(M);
  ex.enter(T, 1, 'B', 100, "AAPL", P + 500); // better price: trades at P
  const auto t = ex.responses(T);
  const auto m = ex.responses(M);
  ASSERT_EQ(types(t), "AE"); // Accepted before the fill it caused
  ASSERT_EQ(types(m), "E");
  EXPECT_EQ(t[1].quantity, 100u);
  EXPECT_EQ(t[1].price, P);
  EXPECT_EQ(t[1].liquidity, 'R');
  EXPECT_EQ(m[0].liquidity, 'A');
  EXPECT_EQ(t[1].match, m[0].match);
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).position, 100);
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 0);
  EXPECT_EQ(ex.accounts[M]->risk().exposure(0).position, -100);
  EXPECT_EQ(ex.accounts[M]->risk().exposure(0).openSell, 200);
  EXPECT_EQ(ex.accounts[T]->liveOrders(), 0u);
  EXPECT_EQ(ex.accounts[M]->liveOrders(), 1u);
}

TEST(Session, IocRemainderIsCanceled) {
  Inline ex = make();
  ex.enter(M, 1, 'S', 40, "AAPL", P);
  ex.enter(T, 1, 'B', 100, "AAPL", P, ouch::tif::Ioc);
  const auto t = ex.responses(T);
  ASSERT_EQ(types(t), "AEC");
  EXPECT_EQ(t[2].quantity, 60u);
  EXPECT_EQ(t[2].reason, 'I');
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 0);
  EXPECT_EQ(ex.accounts[T]->liveOrders(), 0u);
}

TEST(Session, SelfMatchIsPrevented) {
  Inline ex = make();
  ex.enter(T, 1, 'S', 100, "AAPL", P);
  ex.enter(T, 2, 'B', 100, "AAPL", P);
  const auto t = ex.responses(T);
  ASSERT_EQ(types(t), "AAC");
  EXPECT_EQ(t[2].userRef, 2u);
  EXPECT_EQ(t[2].reason, 'Q');
}

TEST(Session, CancelToIntendedSizeThenAll) {
  Inline ex = make();
  ex.enter(T, 1, 'B', 500, "AAPL", P);
  ex.enter(M, 1, 'S', 100, "AAPL", P); // fills 100 of ours
  ex.responses(T);
  // Intended size 300 counts the 100 executed: 200 stay open.
  ex.cancel(T, 1, 300);
  auto t = ex.responses(T);
  ASSERT_EQ(types(t), "C");
  EXPECT_EQ(t[0].quantity, 200u);
  EXPECT_EQ(t[0].reason, 'U');
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 200);
  ex.cancel(T, 1);
  t = ex.responses(T);
  ASSERT_EQ(types(t), "C");
  EXPECT_EQ(t[0].quantity, 200u);
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 0);
  EXPECT_EQ(ex.accounts[T]->liveOrders(), 0u);
  ex.cancel(T, 1); // superfluous: ignored, no response
  EXPECT_TRUE(ex.responses(T).empty());
}

TEST(Session, ReplaceKeepsTheOrderUnderANewRef) {
  Inline ex = make();
  ex.enter(T, 1, 'B', 100, "AAPL", P);
  ex.responses(T);
  ex.replace(T, 1, 2, 300, P - 100);
  auto t = ex.responses(T);
  ASSERT_EQ(types(t), "U");
  EXPECT_EQ(t[0].origUserRef, 1u);
  EXPECT_EQ(t[0].userRef, 2u);
  EXPECT_EQ(t[0].quantity, 300u);
  EXPECT_EQ(t[0].price, P - 100);
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 300);
  ex.cancel(T, 1); // the old ref is gone
  EXPECT_TRUE(ex.responses(T).empty());
  ex.cancel(T, 2);
  t = ex.responses(T);
  ASSERT_EQ(types(t), "C");
  EXPECT_EQ(t[0].quantity, 300u);
}

TEST(Session, ReplaceThatCrossesExecutes) {
  Inline ex = make();
  ex.enter(M, 1, 'S', 100, "AAPL", P);
  ex.enter(T, 1, 'B', 100, "AAPL", P - 1000);
  ex.responses(T);
  ex.replace(T, 1, 2, 100, P);
  const auto t = ex.responses(T);
  ASSERT_EQ(types(t), "UE");
  EXPECT_EQ(t[1].userRef, 2u);
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).position, 100);
  EXPECT_EQ(ex.accounts[T]->liveOrders(), 0u);
}

TEST(Session, ReplaceDownToExecutedCancelsTheRest) {
  Inline ex = make();
  ex.enter(T, 1, 'B', 300, "AAPL", P);
  ex.enter(M, 1, 'S', 100, "AAPL", P);
  ex.responses(T);
  ex.replace(T, 1, 2, 100, P); // 100 executed already: nothing left
  const auto t = ex.responses(T);
  ASSERT_EQ(types(t), "C");
  EXPECT_EQ(t[0].quantity, 200u);
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 0);
}

TEST(Session, ReplaceIncreaseIsRiskChecked) {
  RiskLimits l;
  l.maxSymbolPosition = 500;
  Inline ex = make(l);
  ex.enter(T, 1, 'B', 400, "AAPL", P);
  ex.responses(T);
  ex.replace(T, 1, 2, 600, P);
  auto t = ex.responses(T);
  ASSERT_EQ(types(t), "J");
  EXPECT_EQ(t[0].userRef, 2u);
  EXPECT_EQ(t[0].rejectCode, static_cast<std::uint16_t>(Reject::SymbolPosition));
  // The existing order is untouched and still answers to its ref.
  EXPECT_EQ(ex.accounts[T]->risk().exposure(0).openBuy, 400);
  ex.cancel(T, 1);
  t = ex.responses(T);
  ASSERT_EQ(types(t), "C");
  EXPECT_EQ(t[0].quantity, 400u);
}

TEST(Session, UserRefNumMustIncrease) {
  Inline ex = make();
  ex.enter(T, 5, 'B', 100, "AAPL", P);
  ex.enter(T, 5, 'B', 100, "AAPL", P); // resend: ignored
  ex.enter(T, 3, 'B', 100, "AAPL", P); // lower: ignored
  ex.enter(T, 6, 'B', 100, "AAPL", P);
  const auto t = ex.responses(T);
  ASSERT_EQ(types(t), "AA");
  EXPECT_EQ(t[1].userRef, 6u);
  EXPECT_EQ(ex.accounts[T]->stats().ignored, 2u);
}

TEST(Session, AccountQueryGivesTheNextUserRefNum) {
  Inline ex = make();
  ex.enter(T, 41, 'B', 100, "AAPL", P);
  ex.responses(T);
  std::uint8_t b[4];
  ex.message(T, b, ouch::encodeAccountQuery(b));
  const auto t = ex.responses(T);
  ASSERT_EQ(types(t), "Q");
  EXPECT_EQ(t[0].userRef, 42u);
}

TEST(Session, ValidationRejectCodes) {
  Inline ex = make();
  std::uint32_t ref = 1;
  auto code = [&](char side, std::uint32_t qty, std::string_view sym,
                  std::uint64_t price, char tif = ouch::tif::Day) {
    ex.enter(T, ref++, side, qty, sym, price, tif);
    const auto t = ex.responses(T);
    return t.size() == 1 && t[0].type == 'J' ? static_cast<Reject>(t[0].rejectCode)
                                             : Reject::None;
  };
  EXPECT_EQ(code('X', 100, "AAPL", P), Reject::InvalidSide);
  EXPECT_EQ(code('B', 0, "AAPL", P), Reject::InvalidQuantity);
  EXPECT_EQ(code('B', 1'000'000, "AAPL", P), Reject::InvalidQuantity);
  EXPECT_EQ(code('B', 100, "AAPL", 0), Reject::InvalidPrice);
  EXPECT_EQ(code('B', 100, "AAPL", ouch::kMaxPrice + 1), Reject::InvalidPrice);
  EXPECT_EQ(code('B', 100, "AAPL", ouch::kMarketPrice), Reject::MarketOrder);
  EXPECT_EQ(code('B', 100, "ZZZZ", P), Reject::InvalidSymbol);
  EXPECT_EQ(code('B', 100, "AAPL", P, '5'), Reject::Other);
  EXPECT_EQ(code('B', 100, "AAPL", 250'0000), Reject::FatFinger);
  EXPECT_EQ(code('B', 6'000, "AAPL", P), Reject::OrderSize);
  EXPECT_EQ(code('B', 3'000, "AAPL", P), Reject::OrderNotional); // $570,000
  EXPECT_EQ(code('T', 100, "AAPL", P), Reject::None); // sell short is a sell
  EXPECT_EQ(ex.accounts[T]->liveOrders(), 1u);
}

TEST(Session, KillSwitchCancelsRestingAndBlocksNew) {
  Inline ex = make();
  ex.enter(T, 1, 'B', 100, "AAPL", P);
  ex.enter(T, 2, 'S', 100, "MSFT", 420'0000);
  ex.responses(T);
  ex.toggle(T, 'D', 3);
  auto t = ex.responses(T);
  ASSERT_EQ(types(t), "GCC");
  EXPECT_EQ(t[1].quantity + t[2].quantity, 200u);
  EXPECT_EQ(ex.accounts[T]->liveOrders(), 0u);
  EXPECT_EQ(ex.accounts[T]->risk().totalWorst(), 0);
  // The books no longer hold them: a seller at our old bid rests.
  ex.enter(M, 1, 'S', 100, "AAPL", P);
  EXPECT_EQ(types(ex.responses(M)), "A");
  EXPECT_EQ(ex.matcher->book(0).bestBid(), std::nullopt);

  ex.enter(T, 4, 'B', 100, "AAPL", P);
  t = ex.responses(T);
  ASSERT_EQ(types(t), "J");
  EXPECT_EQ(t[0].rejectCode, static_cast<std::uint16_t>(Reject::KillSwitch));

  ex.toggle(T, 'E', 5);
  ex.enter(T, 6, 'B', 50, "AAPL", P);
  EXPECT_EQ(types(ex.responses(T)), "KAE");
}

TEST(Session, GlobalKillOverridesEnable) {
  Inline ex = make();
  Inline::Send send{&ex};
  ex.enter(T, 1, 'B', 100, "AAPL", P);
  ex.responses(T);
  ex.accounts[T]->kill(true, true, ouch::cancel::Supervisory, send);
  auto t = ex.responses(T);
  ASSERT_EQ(types(t), "C");
  EXPECT_EQ(t[0].reason, 'S');
  ex.toggle(T, 'E', 2); // the client cannot lift the gateway-wide switch
  ex.enter(T, 3, 'B', 100, "AAPL", P);
  EXPECT_EQ(types(ex.responses(T)), "KJ");
  ex.accounts[T]->kill(false, true, ouch::cancel::Supervisory, send);
  ex.enter(T, 4, 'B', 100, "AAPL", P);
  EXPECT_EQ(types(ex.responses(T)), "A");
}

TEST(Session, CancelsBypassRateLimitAndKillSwitch) {
  RiskLimits l;
  l.burst = 2;
  l.ratePerSec = 1;
  Inline ex = make(l);
  ex.enter(T, 1, 'B', 10, "AAPL", P);
  ex.enter(T, 2, 'B', 10, "AAPL", P);
  ex.enter(T, 3, 'B', 10, "AAPL", P);
  auto t = ex.responses(T);
  ASSERT_EQ(types(t), "AAJ");
  EXPECT_EQ(t[2].rejectCode, static_cast<std::uint16_t>(Reject::RateLimit));
  ex.cancel(T, 1);
  ex.cancel(T, 2);
  EXPECT_EQ(types(ex.responses(T)), "CC");
}

TEST(Session, ExposureReturnsToZeroAfterEverythingEnds) {
  Inline ex = make();
  ex.enter(T, 1, 'B', 300, "AAPL", P);
  ex.enter(M, 1, 'S', 100, "AAPL", P);
  ex.replace(T, 1, 2, 250, P);
  ex.cancel(T, 2);
  const Exposure &e = ex.accounts[T]->risk().exposure(0);
  EXPECT_EQ(e.position, 100);
  EXPECT_EQ(e.openBuy, 0);
  EXPECT_EQ(e.openSell, 0);
  EXPECT_EQ(ex.accounts[T]->risk().totalWorst(), 100);
}

TEST(Session, JournalHoldsEverySequencedMessage) {
  Inline ex = make();
  for (std::uint32_t r = 1; r <= 10; ++r)
    ex.enter(T, r, 'B', 10, "AAPL", P - r);
  Journal &j = ex.accounts[T]->journal();
  EXPECT_EQ(j.nextSeq(), 11u);
  std::size_t n;
  ouch::Response r;
  const std::uint8_t *m = j.at(7, n);
  ASSERT_TRUE(ouch::decodeOutbound(m, n, r));
  EXPECT_EQ(r.type, 'A');
  EXPECT_EQ(r.userRef, 7u);
}
