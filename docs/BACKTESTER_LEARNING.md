# Learning path: the tick-level backtester

This is a study guide for the backtester in `cpp/include/bt/` and `cpp/tools/backtest.cpp`. It explains each idea in plain words, in the order it is easiest to learn, and points to the code that implements it. The README's "Backtester" section has the commands and the results.

Read it with the code open. Each section ends with "In the code" and "Try this".

## 0. The map

| File | What it does |
|---|---|
| `cpp/include/itch/itch.hpp` | Decodes ITCH 5.0 messages (already in the repo). |
| `cpp/include/itch/book_builder.hpp` | Rebuilds the real exchange book from them (already in the repo). |
| `cpp/include/bt/fill_model.hpp` | Our own orders: queue position and when they get filled. |
| `cpp/include/bt/backtest.hpp` | The event loop: time, latency, calling the strategy, P&L, mark-outs. |
| `cpp/include/bt/strategies.hpp` | Two strategies: a market maker with inventory skew, and an order-book imbalance strategy. |
| `cpp/tools/backtest.cpp` | Command line tool for a real ITCH file. |
| `cpp/tests/backtest_test.cpp` | Hand-built event sequences, the no-lookahead test, an end-to-end synthetic run. |

## 1. Replaying the market: what the data can and cannot tell you

A backtest of this kind is a replay. We read every message the exchange sent that day, rebuild the order book exactly, and pretend we were also sending orders.

NASDAQ ITCH is "market by order" (also called level 3). Every resting order has its own reference number. When something happens to an order (a trade, a cancel, a delete, a replace) the message names that order. That is much more than "market by price" (level 2) data, which only tells you the total size at each price.

The key limit of any replay: the recorded market never reacts to us. If we had really been in the queue, someone's trade would have hit us instead of the order behind us, and the market might have moved differently. A replay cannot know that. This is called ignoring market impact, and it is the main reason a backtest is a guess, not a measurement. It is a fair guess only when our orders are small next to the real flow.

- In the code: `bt::Backtest` forwards every message to the existing `itch::BookBuilder` (`backtest.hpp`, the `on...` handlers). Our orders live only in `bt::FillModel`; they are never put into the replayed book.
- Try this: count how much of the symbol's executed volume our fills represent (`symbol executed shares` vs `filled` in the tool output). The bigger that share, the less you should trust the result.

## 2. Time and lookahead

Lookahead is when a backtest lets the strategy use information it would not have had yet. It is the most common way backtests lie, and it is usually an accident: a precomputed column, a bar that closes after the decision, an average over the whole day.

Here time only moves with the data. For each message of our symbol the loop does three things, in this order: deliver our orders whose arrival time has passed, apply the message to the book, then call the strategy with a `View` of the book as it is right now. The strategy returns the quotes it wants; the loop turns them into orders that reach the exchange later (section 3). The strategy never gets a pointer to the book or the reader, only the `View` value.

How do you prove there is no lookahead? Cut the data short. If the strategy's decision at message 1000 depended on anything after message 1000, then running on only the first 20,000 messages would change some decision made before the cut. The test runs both strategies on the full synthetic stream and on three prefixes and checks every decision and every fill before the cut is identical. A second test rebuilds the book independently and checks that each `View` shows the book at exactly that message, not a later one.

Mark-outs (section 7) do look into the future on purpose: they are a measurement made after the fact, never an input to the strategy.

- In the code: `Backtest::before()` (things that happen before a message), `Backtest::after()` (refresh the top of book and ask the strategy), `NoLookahead.DecisionsDoNotDependOnLaterEvents` and `NoLookahead.ViewMatchesTheBookAtThatMessage` in `backtest_test.cpp`.
- Try this: break it on purpose. Make `after()` show the strategy the book one message late (or early) and watch the second test fail.

## 3. Latency

Between deciding and the exchange acting on the decision there is a delay: the strategy's own compute time, the network, the exchange gateway. hftbacktest splits it into three parts: feed latency (exchange to us), order entry latency (us to the exchange) and order response latency (exchange back to us).

This backtester models one constant: decision to exchange. A new order sent at time t joins the queue at t + latency. A cancel sent at t takes effect at t + latency, and until then the order can still be filled. That second point matters: a market maker who sees the price move and cancels can still be picked off while the cancel is in flight. Market data reaches the strategy instantly here, which is a simplification: in reality the strategy sees each event late, and the total delay is feed plus order latency.

Because the latency is constant, in-flight messages arrive in the order they were sent, so a plain FIFO queue holds them.

- In the code: `Backtest::reconcile()` schedules `Action`s at `t + latencyNs` in `pending_`; `Backtest::before()` delivers them. A message at exactly the arrival time is processed first (our order is treated as later). Tests: `Backtest.LatencyDecidesQueuePosition` (same data, 1 µs vs 2 µs latency, fill vs no fill) and `Backtest.CancelInFlightCanStillBeFilled`.
- Try this: run the tool with `--latency-us 0`, `50`, `500`, `5000` and compare the 0 ms mark-out and the number of post-only rejects. The README has one such sweep.

## 4. Queue position

At one price, orders are filled first come, first served (price-time priority). If 10,000 shares are resting at the best bid when our 100-share bid arrives, 10,000 shares must trade or be cancelled before we can be filled. Our place in that line is our queue position, and for a passive strategy it decides almost everything: being first in line on a busy level is worth a lot, being last is often worth nothing or worse (you only get filled when the price is about to go through you).

With level 2 data you cannot see the line, only its total size. When the size at your price drops by 300, was that a cancel in front of you (you moved up) or behind you (you did not)? Backtesters on L2 data have to guess:

- A "risk averse" model assumes every cancel came from behind you: you only move up when trades happen at your price (hftbacktest's `RiskAverseQueueModel`).
- Probabilistic models split each decrease between ahead and behind with a probability that depends on where you are in the line (Rigtorp's 2013 post; hftbacktest's `ProbQueueModel` family, which cites it).
- Databento's comparison against order-level data found cancels come mostly from the back of the queue, more than people expect, so L2 models that spread cancels evenly are too optimistic about passive fills.

With ITCH we do not need to guess. Every market order that joins the book gets a sequence number, and our order gets one when it arrives. An order with a smaller number at our price is ahead of us. When it is cancelled, deleted, replaced or executed, its shares come off our "ahead" count; when an order with a larger number goes, nothing changes for us. This is exact, given one assumption: NASDAQ fills displayed orders at one price strictly in time order. hftbacktest's `L3FIFOQueueModel` does the same with market-by-order data.

The assumption can be checked. If the data shows an execution of an order behind us while orders ahead of us are still resting, either FIFO was broken or our bookkeeping is wrong. The tool counts these as the "fifo check". On the real day it is small next to the fill count (README).

- In the code: `FillModel::stamp()` numbers every order; `Backtest::onAddOrder` and `onOrderReplace` stamp market orders (a replace goes to the back of the line, like on the exchange); `FillModel::arrive()` sets our `ahead` to the displayed size at our price; `FillModel::onReduce()` applies the rules. Test: `FillModel.QueuePositionFollowsOrdersAhead`.
- Try this: write a "risk averse" variant of `onReduce` that ignores cancels ahead and compare fill counts. The gap is the value of having order-level data.

## 5. The fill model

The fill model answers: given what the data shows, when would our resting order have traded? Conservative here means: when in doubt, no fill. Being too optimistic about fills is the usual way a market-making backtest makes money that does not exist.

Our order is filled when:

1. an execution hits an order at our price that is behind us, and nothing is ahead of us any more: the incoming order went past our place in line; or
2. an execution on our side happens at a worse price than ours (a lower bid when we are bidding, a higher ask when we are offering): our whole level was taken out.

The fill size is the smaller of what we have left and the executed shares in that one message. Things that never fill us: hidden or midpoint executions ('P' messages, which are not in the displayed queue), and a new order that crosses our price without trading in the data (in reality it might have traded with us).

Our orders are post-only: if one would trade immediately when it arrives (a bid at or above the best ask), it is rejected, because this backtester only models passive orders. With latency, the touch can move while the order is in flight, so higher latency means more rejects.

Compare with hftbacktest's exchange models: its `NoPartialFillExchange` fills an order fully when the price trades through it or when it is at the front of the queue and a trade prints at its price; its `PartialFillExchange` fills by the traded quantity in the second case. Rule 2 above matches "trades through"; rule 1 is "at the front of the queue", made exact by section 4.

- In the code: `FillModel::onReduce()` and `FillModel::arrive()`; fills are booked in `Backtest::record()`. Tests: `FillModel.TradeThroughFillsWholeLevel`, `FillModel.PostOnlyAndInFlightOrders`.
- Try this: fill the whole order in rule 1 instead of `min(remaining, shares)` and see how much the P&L moves. That difference is model risk.

## 6. Inventory risk and the market maker

A market maker quotes a bid and an ask and hopes to buy at the bid and sell at the ask, earning the spread. The risk is inventory: after a run of buys you are long, and if the price falls you lose more than many spreads.

Avellaneda and Stoikov (2008) solved a stylised version of this problem. Their reservation price, equation (8) in the paper, is

    r = s - q * gamma * sigma^2 * (T - t)

where s is the mid-price, q the inventory, gamma the risk aversion, sigma the volatility and T - t the time left. A long market maker (q > 0) values the stock below mid, so it centres its quotes lower: it becomes keener to sell and less keen to buy, which pulls inventory back to zero. The paper also derives an optimal spread around r that widens with risk aversion and volatility and depends on how fast the chance of a fill falls with distance from the mid.

The strategy here keeps the idea and drops the estimation: gamma * sigma^2 * (T - t) becomes one constant, `skewTicks` per lot held, and the half-spread is fixed. Quotes are rounded to the one-cent tick and clamped so they never cross. At `maxPosition` it stops quoting the side that would grow the position. One honest weakness: orders still in flight can be filled after the limit is reached, so the position can overshoot by about one order (the README reports the real maxima).

- In the code: `bt::MarketMaker` in `strategies.hpp`. Test: `Strategies.MarketMakerSkewsWithInventory`.
- Try this: set `--skew 0` and watch the inventory columns; then a large skew, and watch the fill count drop.

## 7. Adverse selection and mark-outs

A passive order gets filled most often exactly when you did not want it to: someone who knows the price is about to move trades with you first. That is adverse selection. It is why "I earn half the spread on every fill" is wrong.

The standard measurement is the mark-out. For each fill, compare the fill price to the mid-price some time h later:

    mark-out(h) = (mid at t+h - fill price) for a buy, (fill price - mid at t+h) for a sell

At h = 0 (the mid just before the fill) it is the spread you captured, usually positive for a passive order. As h grows, the price drifts against you if your fills were adversely selected, and the mark-out falls. If it goes below zero, the spread you earned did not pay for the information you traded against. The tool reports mark-outs at 0, 1 ms, 10 ms, 100 ms, 1 s, 10 s and 60 s, weighted by shares.

- In the code: `Backtest::record()` books h = 0 and queues the later horizons; `Backtest::before()` settles each one at the first message after its due time, with the mid of the book at that moment (`settle()`). Test: the mark-out check at the end of `Backtest.CancelInFlightCanStillBeFilled`.
- Try this: compare the 1 ms mark-out of the market maker with the imbalance strategy on the same symbol. The imbalance strategy tries to quote only where it is less likely to be run over.

## 8. Order-book imbalance

If far more shares are waiting at the best bid than at the best ask, the ask is more likely to be used up first, so the next mid-price move is more likely to be up. Gould and Bonart (2015) tested this on 10 liquid Nasdaq stocks with logistic regressions of the next mid move on the queue imbalance

    imb = (bid size - ask size) / (bid size + ask size)

and found it predicts the direction of the next move, strongly for large-tick stocks (where the spread is usually one tick) and less for small-tick ones. hftbacktest has a tutorial that uses imbalance as an "alpha" to skew a market maker's quotes.

The strategy here uses it the simple way: when imb is above a threshold it joins the bid only, below minus the threshold it joins the ask only, and otherwise it only works the side that reduces inventory. Joining a queue late still means being at the back of it (section 4), which is a large part of why this does not simply print money.

- In the code: `bt::Imbalance` in `strategies.hpp`. Test: `Strategies.ImbalanceJoinsTheHeavySide`.
- Try this: change the threshold (`--threshold 0.3` vs `0.8`) and look at fills and the 1 s mark-out together.

## 9. Reading the results

- Fill rate: filled shares over shares that reached the book. A low number is normal for a strategy that requotes on every top-of-book change: most orders are cancelled before anyone reaches them.
- P&L: cash plus the final position marked at the last two-sided mid of the quoting window ("marked at last mid"), and at the price the position could have been closed at ("closed at last bid/ask"). Gross: no exchange fees, maker rebates or borrow costs. On NASDAQ, a passive fill normally earns a rebate of a fraction of a cent per share, comparable to some of the mark-outs reported here, so fees can change the sign of a result.
- Inventory path: `--fills out.csv` writes every fill with the position after it.
- One day, one symbol, one parameter set is an anecdote. Before believing a number, run more days, vary the parameters, and check it moves for reasons you can explain.

## 10. Where to go next

1. Add a feed latency (delay the `View`), so the strategy acts on stale data as in reality.
2. Add fees and rebates per share, as a config value.
3. Estimate sigma online and use the full Avellaneda-Stoikov spread.
4. Run several days and several symbols, then look at the spread of results, not the best one.
5. Write the "risk averse" L2 queue model from section 4 and measure how far it is from the exact one on the same day.

## Sources studied

Nothing below was copied. Code was read only to understand the design; the implementation here was written for this repo. Reference repositories were cloned into a scratch directory outside this repo, and none of their scripts were run.

| Source | Licence | What was taken from it |
|---|---|---|
| hftbacktest by nkaz001, https://github.com/nkaz001/hftbacktest (docs `order_fill.rst`, `latency_models.rst`, the doc comments of `L3FIFOQueueModel` in `hftbacktest/src/backtest/models/queue.rs`, the markdown of the "Market Making with Alpha - Order Book Imbalance" example) | MIT | The split of latency into feed, order entry and response latency (section 3); the exchange-model fill conditions (trade-through, front of queue) that the rules in section 5 are compared to; the risk-averse vs probabilistic queue models for L2 data and the existence of an exact FIFO model for L3 data (section 4); imbalance used as a market-making signal (section 8); the reminder that replay cannot model market impact (section 1). |
| M. Avellaneda and S. Stoikov, "High-frequency trading in a limit order book", Quantitative Finance 8(3), 2008, 217-224 (PDF at https://math.nyu.edu/~avellane/HighFrequencyTrading.pdf) | Journal article, all rights reserved; read only | The reservation price, equation (8), and the idea of an inventory-dependent quote centre (section 6). The optimal spread formula is described in words only, and is not implemented. |
| E. Rigtorp, "Estimating order queue position", 2013, https://rigtorp.se/2013/06/08/estimating-order-queue-position.html | Blog post, no licence stated; read only | The probabilistic split of size decreases between ahead and behind for L2 data (section 4, as background; not implemented). |
| Databento, "Getting queue position from L2 and order book data", https://databento.com/blog/getting-queue-position-from-l2-and-order-book-data, and the queue-position example in its docs | Company blog and docs; read only | The finding that cancels come mostly from the back of the queue, so evenly-spread L2 queue models overstate passive fills (section 4). |
| M. D. Gould and J. Bonart, "Queue imbalance as a one-tick-ahead price predictor in a limit order book", arXiv:1512.03492, 2015 | arXiv preprint; read the abstract and summary only | The imbalance measure and the evidence that it predicts the next mid move on Nasdaq stocks (section 8). |
| NASDAQ TotalView-ITCH 5.0 specification | NASDAQ document | Message layouts and the order lifecycle; already used by the existing decoder. |
