# GoXChange

A limit order book written twice: a Go version behind a gRPC server, and a C++20 version built for latency. Both support limit, market, IOC and FOK orders, cancel, modify and self-trade prevention, with price-time priority.

## Go (`cmd/`, `internal/`)

- `cmd/engine`: matching engine behind gRPC on `127.0.0.1:50051`, with a streaming feed of trades and book snapshots.
- `cmd/replay`: mirrors the live Binance depth stream into the engine (`-source binance -symbol btcusdt`).
- `cmd/monitor`: terminal view of the book and price history.
- `cmd/capture`: records a Binance depth snapshot, depth updates and trades to a text file for offline replay.

```bash
go test -race ./...
go run ./cmd/engine
```

## C++ (`cpp/`)

- `include/lob/order_book.hpp`: single-threaded book. Fixed-size object pool, intrusive FIFO per price level, sorted price vector, generation-checked order ids.
- `include/lob/spsc_queue.hpp`, `mpsc_queue.hpp`: lock-free ring buffers (cache-line padded, cached indices for the SPSC one).
- `include/lob/engine.hpp`: book on its own pinned thread, fed and drained through the queues.
- `tests/`: unit tests, plus a differential test against a simple `std::map` book.

```bash
cd cpp
cmake -B build && cmake --build build -j
./build/lob_tests
```

### Benchmarks

Each benchmark says what it times. Latencies are one call into the book, bracketed by `lfence` + `rdtsc`, with the timer's own cost subtracted (about 20 ns here, so p50 values are rounded to about 10 ns). Run them on a pinned core: the second argument is the core.

| Command | What it measures |
|---|---|
| `./build/bench_book [ops] [core] [dist_file]` | Synthetic workload: per-operation latency for add, cancel and match, with cycles, instructions, branch misses and cache misses per op. Compared with a `std::map` book. |
| `./build/bench_replay <capture.txt> [core] [dist_file]` | Replays a captured Binance depth feed as add, cancel and match operations. |
| `./build/bench_queue [items] [samples]` | Throughput, one-way and round-trip latency of the SPSC and MPSC queues against an unpadded copy (false sharing), mutex baselines and Boost.Lockfree (when installed). See Lock-free queues below. |
| `./build/bench_engine [ops] [ops_per_sec]` | Round trip through both queues and the engine thread. |

Real data replay, 5 minutes of BTCUSDT depth and trades (about 125k timed operations), AMD Ryzen 5 220 laptop, one pinned core:

| Class | p50 | p99 | p99.9 |
|---|---|---|---|
| add | 80 ns | 863 ns | 943 ns |
| cancel | 70 ns | 913 ns | 1,083 ns |
| match (IOC) | 20 ns | 50 ns | 130 ns |

The replay turns each depth update into a cancel and a new order at that price, and each trade into an IOC order. It does not model queue position or exchange latency. Record your own capture and run it on your machine; the numbers move with the hardware and the market.

```bash
go run ./cmd/capture -symbol btcusdt -dur 5m -out cpp/data/btcusdt.txt
./cpp/build/bench_replay cpp/data/btcusdt.txt 2
```

`perf` counters need `perf_event_paranoid` of 2 or lower; otherwise the benchmark prints `perf unavailable`.

### Lock-free queues

`SpscQueue` (one producer, one consumer) and `MpscQueue` (several producers, one consumer) are bounded rings of trivially copyable items with a power-of-two capacity, so a slot index is a mask, not a division. Indices run freely and are never reset.

Design:

- SPSC: the tail is written only by the producer and the head only by the consumer, each on its own 64-byte cache line. The writer publishes its index with a release store after writing (or reading) the slot, and the other side loads it with acquire, which is what makes the slot contents visible. Each side reads its own index relaxed. Each side also keeps a plain copy of the other side's index on its own line and reloads the shared one only when the queue looks full or empty, so in steady state the index lines are not passed back and forth on every item.
- MPSC: Dmitry Vyukov's bounded queue with one consumer. Each slot holds a sequence number. A producer claims a position with a relaxed CAS on the shared enqueue index (the CAS only decides which producer gets the slot), writes the value, and publishes it with a release store of the slot's sequence; the consumer acquires that sequence before reading the value. The consumer is the only writer of the dequeue index, so it reads it relaxed. It is not lock-free in the strict sense: a producer descheduled between its CAS and its publish holds up the consumer at that slot until it runs again.

Tests (`tests/spsc_queue_test.cpp`, `tests/mpsc_queue_test.cpp`): besides FIFO, full and empty cases, a stress test pushes 50 million items through each queue (SPSC: one producer and one consumer; MPSC: four producers). Each item carries a check word derived from its sequence number, and the consumer checks that every item arrives exactly once, in order (per producer for the MPSC queue), with a valid check word. `LOB_STRESS_ITEMS` changes the count.

The whole suite passes under ThreadSanitizer and under AddressSanitizer + UndefinedBehaviorSanitizer, including the full 50 million item stress tests. TSan reported no warnings.

```bash
cmake -B build-tsan -DLOB_TSAN=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-tsan -j4 --target lob_tests
./build-tsan/lob_tests                              # ThreadSanitizer
cmake -B build-asan -DLOB_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug && cmake --build build-asan -j4 --target lob_tests
./build-asan/lob_tests                              # ASan + UBSan
```

`bench_queue` pins the consumer to core 2 and producers to cores 4, 6, 8, 10 (separate physical cores, no SMT siblings), with 1024-slot queues of 8-byte items. Throughput is 20 million items through the queue, timed on the consumer. One-way latency: the producer writes an `rdtsc` stamp into the item, pushes it, and waits about 600 ns before the next one so the queue is empty; the consumer subtracts the stamp from its own `rdtsc` on pop (the TSC on this CPU is invariant, and like the repo's earlier one-way numbers this assumes it is synchronized across cores). Round trip: the stamp goes to an echo thread on one queue and comes back on a second queue of the same type, read against the same core's clock. 100,000 samples each. Lock-free queues spin on a full or empty queue; the condvar queue sleeps.

Results: median of 5 consecutive runs, AMD Ryzen 5 220 (6 cores, 12 threads, Zen 4), g++ 16.2 `-O3 -march=native`, Boost 1.92, Linux 7.3, laptop on battery with the `amd-pstate-epp` driver in `balance_power` (no fixed frequency). The benchmark does one untimed warm-up pass first: without it the first row's one-way p99.9 came out 2 to 6 times higher than a repeat of the same row in the same process (the cause was not pinned down).

| Queue | Producers | Throughput (M items/s) | One-way p50 / p99 / p99.9 (ns) | Round trip p50 / p99 / p99.9 (ns) |
|---|---|---|---|---|
| `SpscQueue` | 1 | 332 | 110 / 351 / 1,383 | 200 / 641 / 3,116 |
| unpadded SPSC (same ring, no padding or cached indices) | 1 | 151 | 120 / 321 / 1,373 | 210 / 451 / 2,996 |
| Boost `lockfree::spsc_queue` | 1 | 148 | 120 / 321 / 1,282 | 210 / 461 / 3,687 |
| mutex + `std::deque`, spinning | 1 | 13.7 | 601 / 5,220 / 13,255 | 1,583 / 6,182 / 13,486 |
| mutex + condvar `std::queue` | 1 | 9.5 | 1,793 / 6,593 / 25,058 | 8,246 / 16,782 / 34,295 |
| `MpscQueue` | 1 | 143 | 70 / 180 / 1,182 | 140 / 281 / 751 |
| Boost `lockfree::queue` (MPMC) | 1 | 5.0 | 160 / 521 / 1,583 | 361 / 812 / 3,787 |
| `MpscQueue` | 4 | 14.0 | | |
| mutex + `std::deque`, spinning | 4 | 5.9 | | |
| mutex + condvar `std::queue` | 4 | 4.7 | | |
| Boost `lockfree::queue` (MPMC) | 4 | 3.6 | | |

What the numbers say:

- Throughput is the stable part. The padded SPSC queue with cached indices moves about 2.2 times the items per second of the same ring without them, and of Boost's `spsc_queue`, and 24 to 35 times the mutex queues. Across the 5 runs it ranged from 236 to 348 M items/s.
- One-way p50 of an idle SPSC queue is 110 ns, about the same as Boost's. The MPSC queue is lower, 70 ns. The likely reason: its consumer spins on the slot's sequence number, which shares a cache line with the value, so one line moves per item; an idle SPSC consumer fetches the tail line and then the slot line. Under load the SPSC queue's cached indices win, hence its higher throughput.
- p99 and p99.9 move a lot between runs on this machine (the SPSC one-way p99.9 ranged from 0.75 to 2.8 µs), so read them as rough upper bounds, not as a ranking.
- With four producers all CAS the same enqueue index, so that line bounces between cores: 14.0 M items/s in total, against 5.9 for the spinning mutex queue and 4.7 for the condvar queue.

## ITCH 5.0 feed handler (`cpp/include/itch/`, `cpp/tools/`)

Reads a NASDAQ TotalView-ITCH 5.0 file, rebuilds one order book per symbol with the C++ `lob::OrderBook` above, and measures the replay.

- `include/itch/itch.hpp`: zero-copy decoder for the NASDAQ file framing (2-byte big-endian length, then the message). Decodes S, R, A, F, E, C, X, D, U and P with fixed-offset big-endian loads (`memcpy` + `__builtin_bswap*`). Other types are skipped by their length. No heap allocation, no virtual calls (the handler is a template parameter). Bounds are checked once per frame; a known type with the wrong length, a zero length or a truncated tail stops the reader with an error and the byte offset.
- `include/itch/book_builder.hpp`: books keyed by stock locate. An open-addressing map (`order_map.hpp`) takes an ITCH order reference to the id the book returned. Add rests the order, E/C/X shrink it in place (queue position kept), D removes it, U removes it and adds the new reference on the same side at the back of the queue, P is only counted. It also tracks best bid/offer per symbol and counts anomalies (unknown or duplicate references, overfills, rejected adds).
- `order_book.hpp` gained two hooks for this: `rest()` (add without matching, since the exchange already matched) and `reduce()` (shrink a resting order in place).
- `support/itch_synth.hpp`, `tools/itch_synth.cpp`: deterministic synthetic ITCH generator for tests and the synthetic benchmark. It is random order flow, not market data.
- Tests (`tests/itch_parser_test.cpp`, `tests/itch_book_test.cpp`, part of `lob_tests`): hand-built byte arrays for each message type, including boundary values. A differential test replays synthetic streams and compares every level of every book, and the best bid/offer, against a naive `std::map` reference that decodes the bytes on its own. Further tests cover every truncation point, random corruption, and replace/cancel/execute edge cases.

```bash
cd cpp
cmake -B build && cmake --build build -j
./build/lob_tests                                   # all tests
cmake -B build-asan -DLOB_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug && cmake --build build-asan -j3
./build-asan/lob_tests                              # ASan + UBSan
./build/itch_synth data/synth_itch.bin --symbols 1000 --messages 20000000 --seed 1
./build/itch_replay data/synth_itch.bin [--symbols N] [--limit-msgs M] [--core C] [--passes P] [--no-latency]
```

### Real data

NASDAQ publishes free ITCH 5.0 sample days at https://emi.nasdaq.com/ITCH/. The files are several GB each and gzip-compressed. Decompress one first (`gunzip -k`); `itch_replay` reads the uncompressed file unchanged and refuses a gzip file with the hint (`itch_replay --gunzip-hint`). The file is mmap'd. Make sure the page cache can hold it, or the timed passes will include disk reads.

### Method

1. A plan scan (not timed) finds each symbol's peak number of live orders, so every book's fixed pool is sized up front and the replay loop does not allocate. `--symbols N` keeps books only for the N symbols with the most adds. Messages for other symbols are still decoded and counted.
2. Throughput: fresh books, and the whole replay is timed as one batch with no per-message timer. The best of `--passes` is reported, with perf counters per message.
3. Latency: fresh books, and each `Reader::next` call (decode plus book update) is bracketed by `lfence` + `rdtsc`, with the timer cost subtracted. That is the same method as `bench_replay`, so p50 values are near the timer's resolution (about 10 ns). The per-message mean here is higher than the batch mean because the fences serialize the pipeline.
4. Memory: peak RSS (it includes the mmap'd file pages and the plan scan), plus anonymous and file-backed RSS with one set of books alive.

### Results (real NASDAQ data)

NASDAQ sample day 12302019 (8.25 GB uncompressed), same machine and flags as below, one pinned core, best of 3 passes. All 268,744,780 messages replayed with zero anomalies (no unknown or duplicate references, overfills or rejected adds), and no live orders were left at the end of the day. The p99.9 and max are dominated by OS interrupts and page faults on the mmap'd file, so read them as upper bounds.

| File | Messages | Throughput | Mean | p50 | p99 | p99.9 | Peak RSS |
|---|---|---|---|---|---|---|---|
| 12302019.NASDAQ_ITCH50 | 268.7 M | 4.99 M msgs/s (200.3 ns/msg) | 257 ns | 190 ns | 853 ns | 2,267 ns | 3,506 MiB (includes mmap'd file pages and the plan scan; with books alive: 870 MiB anon, 2,515 MiB file-backed) |

### Two-thread pipeline (`--pipeline`)

`include/itch/pipeline.hpp`: a reader thread frames and decodes each message and pushes the decoded struct (one 64-byte cache line, holding pointers into the mmap'd file for the symbol and MPID) through a 1024-slot `SpscQueue` to the book builder on the calling thread. The builder gets the same calls in the same order as in the single-threaded replay. `itch_replay --pipeline` times it after the single-threaded passes and exits non-zero unless the two produce identical stats. `tests/itch_book_test.cpp` checks the same on a synthetic stream, with an 8-slot queue so the full and empty paths run constantly, and checks that a truncated file stops both paths at the same byte.

```bash
./build/itch_replay ../data/itch/12302019.NASDAQ_ITCH50 --no-latency --passes 3 --pipeline --core 2 --reader-core 4
```

Full NASDAQ day 12302019, book builder on core 2, reader on core 4 (separate physical cores), best of 3 passes each, two separate runs on the same laptop on battery:

| Run | Single thread | Pipeline | Pipeline / single |
|---|---|---|---|
| 1 | 4.25 M msgs/s (235.2 ns/msg) | 4.06 M msgs/s (246.1 ns/msg) | 0.96x |
| 2 | 4.78 M msgs/s (209.2 ns/msg) | 4.54 M msgs/s (220.1 ns/msg) | 0.95x |

Both modes produced identical results in both runs: 268,744,780 messages with the same count per type, 711,223,674 executed shares, 29,134,677 best bid/ask changes, zero anomalies and zero live orders at the end. Single-thread throughput here is below the 4.99 M msgs/s above, and differs between the two runs; the earlier figure was taken under different power and page-cache conditions. Only 1.1 to 1.5 GB of the 8.25 GB file was still resident at the end of these runs, so every pass also read from disk, in both modes.

The pipeline is about 5% slower. Two measurements on the same file (taken with a small separate program, not part of the repo) explain most of it:

- Decoding alone (`Reader` with an empty handler) costs 27 ns per message, about 12% of the single-threaded time. The book update is the rest, and it stays on one thread, so splitting off the decoder can save at most that 12%.
- Decode plus the queue hop with no book work runs at 94 ns per message, about 10.6 M msgs/s. Each message is a full cache line written on one core and read on another, so the book thread likely takes a cross-core cache miss per message, where the single-threaded replay reads the file sequentially and the hardware prefetcher hides most of that latency. On this machine the hop costs more than the decoding it removes.

A split like this pays off only when the work moved to the other thread costs more than one cache-line transfer per message.

### Synthetic benchmark (not market data)

`itch_synth --symbols 1000 --messages 20000000 --seed 1`, then `itch_replay data/synth_itch.bin --core 2 --passes 3`. AMD Ryzen 5 220, g++ 16.2 with the repo's Release flags (`-O3 -march=native`), one pinned core. The stream has 20,000,000 messages, 1000 symbols and about 200,000 live orders. Each message picks a uniformly random live order, which is harder on the cache than a real feed, where activity clusters on recent orders near the touch. The numbers below come from two consecutive runs.

| Metric | Run 1 | Run 2 |
|---|---|---|
| Throughput (batch) | 5.71 M msgs/s, 175.1 ns/msg | 5.74 M msgs/s, 174.1 ns/msg |
| Per msg (perf) | 603 cycles, 294 instr, 17.2 cache misses | 597 cycles, 294 instr, 17.3 cache misses |
| Latency mean / p50 / p99 / p99.9 | 282 / 261 / 672 / 1,946 ns | 282 / 261 / 682 / 1,936 ns |
| Peak RSS (incl. 616 MiB mmap'd file) | 717.7 MiB | 717.6 MiB |
| Anon RSS, books alive | 98.3 MiB | 98.3 MiB |

## Backtester (`cpp/include/bt/`, `cpp/tools/backtest.cpp`)

A tick-level backtester for passive strategies on one symbol of an ITCH file, built on the feed handler above. `docs/BACKTESTER_LEARNING.md` is a study guide: each concept (queue position, fill model, latency, inventory risk, adverse selection) in plain words, in learning order, with the code that implements it and the sources it draws on.

- `bt/fill_model.hpp`: our own resting orders and their exact place in the queue. ITCH names the order behind every execution and cancel, so each market order gets a sequence number and our order's "shares ahead" goes down only when an order that was there before us leaves. We are filled when an execution reaches an order behind us with nothing left ahead, or when our side trades at a worse price than ours (our level was taken out), for the smaller of our remaining size and the executed shares. Orders are post-only.
- `bt/backtest.hpp`: the event loop. Every message goes to `itch::BookBuilder`; for the chosen symbol, in-flight orders and cancels are delivered when their arrival time has passed, the fill model sees each change before the book applies it, and then the strategy is asked for quotes with a `View` of the book at that message. Its orders and cancels reach the exchange after a constant latency, and can be filled until a cancel lands. Mark-outs are settled at the first message after each horizon.
- `bt/strategies.hpp`: a fixed-spread market maker whose quote centre moves against its inventory (the Avellaneda-Stoikov reservation price with the risk term folded into one constant), and an order-book imbalance strategy that joins the side with the much larger queue.
- Tests (`tests/backtest_test.cpp`, part of `lob_tests`): hand-built event sequences for each queue and fill rule, latency deciding a fill, a cancel in flight being filled, the final mark, and an end-to-end synthetic run that must repeat exactly and whose cash and position must rebuild from the fills. The no-lookahead test runs each strategy on the full synthetic stream and on three prefixes of it: every decision and fill before the cut must be identical, so no decision can depend on a later event. A second test checks each `View` against an independently rebuilt book at that message.

```bash
cd cpp
cmake -B build && cmake --build build -j
./build/backtest ../data/itch/12302019.NASDAQ_ITCH50 --symbol AAPL --strategy mm --latency-us 50 --fills aapl.csv
./build/backtest ../data/itch/12302019.NASDAQ_ITCH50 --symbol AAPL --strategy obi --threshold 0.6
```

The tool finds the symbol's locate in the stock directory, rebuilds only that book, and refuses to report if the book saw any anomaly. With the file in the page cache a run takes about 9 seconds here.

### Results: NASDAQ 12302019, one day

These are simulations on one recorded day with simplified fills, not live trading results. Defaults for every run: quoting window 09:35 to 15:55, 100-share orders, position limit 500 shares, latency 50 µs (except the sweep), market maker half-spread 0.5 ticks (join the touch when the spread is one tick) and skew 0.5 ticks per 100 shares held, imbalance threshold 0.6. P&L is gross (no fees, rebates or borrow), with the final position marked at the last two-sided mid of the window. Mark-outs are in cents per share, share-weighted; positive means the fill was good for us.

| Symbol, strategy | Fills | Shares filled | Fill rate (shares) | P&L | P&L per share | Mark-out 0 / 1 ms / 1 s / 60 s | Max long / short, mean abs position |
|---|---|---|---|---|---|---|---|
| AAPL, market maker | 10,907 | 685,172 | 4.21% | -$8,966 | -1.31¢ | +0.65 / -0.71 / -1.17 / -1.35 | 565 / -542, 86.6 |
| AAPL, imbalance | 2,812 | 187,942 | 1.96% | -$1,733 | -0.92¢ | +0.99 / -0.39 / -0.91 / -0.93 | 266 / -268, 52.6 |
| MSFT, market maker | 3,760 | 240,528 | 4.98% | -$711 | -0.30¢ | +0.53 / -0.21 / -0.26 / -0.28 | 517 / -290, 47.5 |
| MSFT, imbalance | 1,163 | 87,558 | 1.78% | -$212 | -0.24¢ | +0.53 / -0.22 / -0.30 / -0.22 | 357 / -196, 45.6 |

Latency sweep, AAPL market maker, same day:

| Latency | Shares filled | Post-only rejects | P&L | Mark-out 0 / 1 ms / 1 s | Max long |
|---|---|---|---|---|---|
| 0 | 691,775 | 58 | -$8,909 | +0.68 / -0.67 / -1.14 | 596 |
| 5 µs | 694,957 | 81 | -$8,810 | +0.67 / -0.68 / -1.15 | 579 |
| 50 µs | 685,172 | 495 | -$8,966 | +0.65 / -0.71 / -1.17 | 565 |
| 500 µs | 704,618 | 1,914 | -$10,084 | +0.56 / -0.81 / -1.27 | 582 |
| 5 ms | 740,285 | 5,594 | -$11,464 | +0.38 / -0.96 / -1.42 | 734 |

What the numbers say:

- Adverse selection dominates. Every run captures spread at the moment of the fill (positive 0 ms mark-out) and gives all of it back within a millisecond: the mid moves against the fill. Joining a one-tick queue at the back mostly gets filled when the price is about to go through that level. Both simple strategies lose money gross on this day.
- The imbalance filter fills less and loses less per share on AAPL, and its 1 ms mark-out is about half the market maker's, but it is still negative. On MSFT the two are close.
- More latency means more fills and worse fills: stale quotes are left in the book while the price moves, and are hit. Above 50 µs the post-only rejects also rise, because the touch moves while the order is in flight.
- The fifo check (executions of an order behind ours while the data still had orders ahead of it) was 11 for the AAPL market maker against 10,907 fills, 178 for the MSFT market maker against 3,760: the FIFO assumption mostly holds, but not perfectly.
- The position limit is overshot (up to 734 shares against 500) because orders already in flight still fill after the limit is reached.

### Limitations

- One day, two symbols, one parameter set each. Nothing here says the strategies would win or lose on another day.
- No market impact: our orders are not in the replayed book, so the orders behind ours still trade in the data, and fills do not remove volume from anyone else. Our market maker's fills are about 13% of AAPL's displayed executed shares on NASDAQ that day, which is far too large for this assumption to be comfortable.
- The fill rules are simplified: hidden and midpoint executions never fill us, a new order that would cross ours is not a fill, and the fill size is capped at what the data shows reaching the order behind us.
- One constant latency for orders and cancels; market data reaches the strategy instantly. No fees, rebates, borrow, or exchange order limits. One venue (NASDAQ), so the "market" is only NASDAQ's book.
- The market maker is not the Avellaneda-Stoikov optimal policy: it uses a fixed spread and a fixed skew constant, with no volatility estimate.

## Order-entry gateway (`cpp/include/gw/`, `cpp/tools/gw_*.cpp`)

A TCP order-entry gateway that speaks NASDAQ's SoupBinTCP 3.00 and OUCH 5.0, runs pre-trade risk checks on every order, and uses the order book above as the exchange behind it. `docs/GATEWAY_LEARNING.md` is the study guide: the order lifecycle, OUCH messages, SoupBinTCP framing and heartbeats, sequence numbers and recovery, pre-trade risk, the kill switch and the thread layout, in plain words and in learning order, with the files that implement each and the sources each idea came from. `docs/DEMO.md` has the demo commands.

- `gw/soupbin.hpp`, `gw/ouch.hpp`: framing and the OUCH codec. Fields are read and written at fixed offsets straight from the socket buffer; no allocation, no copies into intermediate structs beyond the decoded fields. Inbound Enter, Replace, Cancel, Disable/Enable Order Entry and Account Query; outbound System Event, Accepted, Replaced, Canceled, Executed, Rejected and the Disable/Enable and Account Query responses. Appendages are validated and ignored.
- `gw/risk.hpp`: max order size, max notional, price collar against a reference price (fat finger), per-symbol and total position limits on the worst case (position plus all open orders on one side), and an order-rate token bucket. Each check has its own OUCH reject code (two gateway-local codes for the kill switch and the per-symbol limit). Accepted orders reserve their full size; cancels are never blocked.
- `gw/session.hpp`: one account's OUCH state machine, the kill switch (cancel all resting orders, reject new ones), and a journal of every sequenced message, which is both the outbox and the replay source after a reconnect.
- `gw/exchange.hpp`: one `lob::OrderBook` per symbol, driven by fixed-size commands, answering with fixed-size events.
- `gw/server.hpp`: an accept thread, one pinned busy-polling thread per connected session that owns its account (no locks on the order path), and one pinned engine thread, joined by the existing `MpscQueue` (sessions to engine) and one `SpscQueue` per account (engine to session). Cancel on disconnect. Why one thread per session, and what it costs, is in the learning guide, section 7.
- Tools: `gw_server`, `gw_dash` (ANSI terminal dashboard, interactive or a scripted demo), `gw_load` (loopback load generator), `bench_gateway` (in-process latency).

```bash
cd cpp
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/gw_tests
./build/gw_server &               # 127.0.0.1:15000
./build/gw_dash --demo            # or without --demo for the interactive dashboard
```

### Tests

`gw_tests` has 63 tests:

- Protocol (`tests/gw_protocol_test.cpp`): every message built byte by byte from the spec's tables and compared in both directions; truncated, oversized and malformed packets and appendages; split and coalesced TCP reads.
- Risk (`tests/gw_risk_test.cpp`): each limit exactly at its value (accepted) and one unit past it (rejected), on both sides; the token bucket's burst, refill and cap. A property test sends 2 million random orders, replaces and cancels from two accounts on three symbols, with the kill switch toggled every ~2,000 steps, and checks from the gateway's answers alone that no accepted order ever breached a limit, that every risk reject code occurred, and that the kill switch left no live order.
- Session (`tests/gw_session_test.cpp`): the order lifecycle, replace and cancel rules, resends, the kill switch, the journal.
- End to end (`tests/gw_e2e_test.cpp`): real loopback TCP against a running gateway: login and rejects, trading, risk rejects over the wire, both kill switches, a malformed packet dropping the client, reconnect and replay from a chosen sequence number, heartbeats and idle timeout, and 20,000 orders in flight.

All 63 pass in a Release build, under AddressSanitizer + UndefinedBehaviorSanitizer (`-DLOB_SANITIZE=ON`) and under ThreadSanitizer (`-DLOB_TSAN=ON`), with no sanitizer reports. UBSan found one real bug on the way (a null pointer passed to `memcpy` for an empty field), fixed in the commit that added the gateway.

Three bugs can be compiled in with `-DGW_BUG=N` to check that the tests would notice them. `tools/gw_bugs.sh` builds each and lists the failing tests (property test at 200,000 steps):

```
bug 1: caught by 4 test(s):
  Risk.FailedCheckChangesNothing
  Risk.FillsAndReleasesMoveExposure
  Risk.SymbolPositionBoundaryBothSides
  Risk.TotalPositionBoundary
bug 2: caught by 6 test(s):
  Gateway.GlobalKillSwitch
  Gateway.KillSwitchPullsRestingOrders
  Gateway.ReconnectReplaysWhatWasMissed
  RiskProperty.NoAcceptedOrderEverBreachesALimit
  Session.GlobalKillOverridesEnable
  Session.KillSwitchCancelsRestingAndBlocksNew
bug 3: caught by 3 test(s):
  RiskProperty.NoAcceptedOrderEverBreachesALimit
  TokenBucket.BurstThenRefill
  TokenBucket.LongIdleCapsAtBurst
```

1. The per-symbol position check uses `>=` instead of `>`, rejecting an order that lands exactly on the limit.
2. The kill switch blocks new orders but returns before canceling resting ones.
3. The token bucket adds tokens without moving its clock forward, so every call refills again and the rate limit lets too much through.

### Benchmarks

Machine: AMD Ryzen 5 220 (Zen 4, 6 cores / 12 threads, 16 MiB L3) laptop on AC power, Linux 7.3, `amd-pstate-epp` with the `balance_performance` preference (no frequency pinning), g++ 16.2 `-O3 -march=native`. Threads pinned to separate physical cores (2, 4, 6, 8). Each number is one run; reruns moved the in-process p50 of an enter between 180 and 240 ns.

Gateway-internal latency (`./build/bench_gateway 1000000 2 4`): one sample is a SoupBinTCP packet already in a buffer, through framing, OUCH decode, risk, the order book and OUCH encode into the journal, to a framed SoupBinTCP packet in the send buffer. No system calls are timed. Each order is a passive 100-share bid that rests (book insert), followed by a cancel; 2,000 resting offers from another account keep the book non-empty. `inline` runs session and engine on one thread; `threaded` uses the gateway's real layout, with an MPSC hop to the engine core and an SPSC hop back, one order in flight.

| Path | p50 | p99 | p99.9 |
|---|---|---|---|
| inline enter, risk on | 240 ns | 972 ns | 2,084 ns |
| inline cancel, risk on | 50 ns | 200 ns | 501 ns |
| inline enter, risk off | 240 ns | 862 ns | 1,874 ns |
| inline cancel, risk off | 50 ns | 180 ns | 451 ns |
| threaded enter, risk on | 471 ns | 1,423 ns | 3,266 ns |
| threaded cancel, risk on | 260 ns | 701 ns | 1,453 ns |
| threaded enter, risk off | 471 ns | 1,342 ns | 2,765 ns |
| threaded cancel, risk off | 260 ns | 671 ns | 1,272 ns |

The risk checks alone (`check` then `release`, batch mean over 10 million orders) cost 4.9 ns per order. That is why risk on and risk off are indistinguishable above: the difference is below the run-to-run noise of the whole path, which is dominated by the book insert, the journal encode and, when threaded, the two cross-core queue hops (about 250 ns).

Loopback (`gw_server --engine-core 4 --session-cores 6`, `gw_load --core 8`, the client also busy-polls). The round trip is Enter Order sent to Order Accepted received, measured by the client, with one order in flight; throughput is with 64 enter+cancel pairs in flight and counts inbound OUCH messages:

| | Round trip p50 | p99 | p99.9 | Throughput |
|---|---|---|---|---|
| risk on | 10.8 µs | 18.9 µs | 35.0 µs | 230,029 msgs/s (115,015 orders/s) |
| risk off | 10.8 µs | 17.2 µs | 31.1 µs | 227,682 msgs/s (113,841 orders/s) |

This is loopback TCP on one machine: two trips through the kernel's TCP stack, no network card, no switch, no wire, no kernel bypass. It is not exchange wire latency. Most of the ~11 µs round trip is the kernel, not the gateway (compare the in-process numbers). The client makes one `send` system call per message (the gateway already writes each batch of answers with one call), and the throughput run is bound by system calls; batching the client's writes would raise it, and was not done.

### Demo

`docs/DEMO.md` has the commands. This is a real run of `./build/gw_dash --demo --plain` against a fresh `./build/gw_server` with default limits (max 5,000 shares, $500k notional, 5% collar, 10,000 shares per symbol, 25,000 total, 50 orders/s with a burst of 20). Repetitive lines are elided where marked with `...`.

```

[  0.002] == 1. liquidity: the maker offers 10,000 AAPL at the reference + 5c
[  0.002] MAKER  -> offers 4 x 2500 AAPL @ 190.05

[  0.479] == 2. normal flow: buy, rest a bid, move it with a replace
[  0.479] TRADER -> enter #1 BUY 500 AAPL @ 190.05
[  0.479] TRADER <- accepted #1 (order ref 5)
[  0.479] MAKER  <- executed 500 @ 190.05
[  0.479] TRADER <- executed #1 500 @ 190.05 (removed liquidity)
[  0.917] TRADER -> enter #2 BUY 1000 AAPL @ 190.10
[  0.917] TRADER <- accepted #2 (order ref 6)
[  0.917] MAKER  <- executed 1000 @ 190.05
[  0.917] TRADER <- executed #2 1000 @ 190.05 (removed liquidity)
[  1.355] TRADER -> enter #3 BUY 300 AAPL @ 189.50
[  1.355] TRADER <- accepted #3 (order ref 7)
[  1.794] TRADER -> replace #3 with #4 300 @ 189.60
[  1.794] TRADER <- replaced #3 by #4, 300 open @ 189.60

[  2.232] == 3. fat fingers: price, size and notional limits
[  2.232] TRADER -> enter #5 BUY 100 AAPL @ 247.00
[  2.232] TRADER <- REJECTED #5: fat finger (price collar) (0x0026)
[  2.670] TRADER -> enter #6 BUY 8000 AAPL @ 190.05
[  2.670] TRADER <- REJECTED #6: max order size (0x0031)
[  3.109] TRADER -> enter #7 BUY 2700 AAPL @ 190.05
[  3.109] TRADER <- REJECTED #7: max notional (0x0030)

[  3.547] == 4. rate burst: 30 orders at once against a bucket of 20
[  4.047] TRADER -> enter #8 BUY 10 MSFT @ 419.00
[  4.047] TRADER -> enter #9 BUY 10 MSFT @ 418.95
    ... 27 more like these ...
[  4.047] TRADER -> enter #37 BUY 10 MSFT @ 417.55
[  4.047] TRADER <- accepted #8 (order ref 9)
[  4.047] TRADER <- accepted #9 (order ref 10)
    ... 17 more like these ...
[  4.047] TRADER <- accepted #27 (order ref 28)
[  4.047] TRADER <- REJECTED #28: order rate limit (0x0029)
[  4.047] TRADER <- REJECTED #29: order rate limit (0x0029)
    ... 7 more like these ...
[  4.048] TRADER <- REJECTED #37: order rate limit (0x0029)

[  4.486] == 5. position limit: keep buying AAPL until the gateway says no
[  4.486] TRADER -> enter #38 BUY 2500 AAPL @ 190.05
[  4.486] TRADER <- accepted #38 (order ref 29)
[  4.486] MAKER  <- executed 1000 @ 190.05
[  4.486] MAKER  <- executed 1500 @ 190.05
[  4.486] TRADER <- executed #38 1000 @ 190.05 (removed liquidity)
[  4.486] TRADER <- executed #38 1500 @ 190.05 (removed liquidity)
[  4.924] TRADER -> enter #39 BUY 2500 AAPL @ 190.05
[  4.924] TRADER <- accepted #39 (order ref 30)
[  4.924] MAKER  <- executed 1000 @ 190.05
[  4.924] MAKER  <- executed 1500 @ 190.05
[  4.924] TRADER <- executed #39 1000 @ 190.05 (removed liquidity)
[  4.924] TRADER <- executed #39 1500 @ 190.05 (removed liquidity)
[  5.363] TRADER -> enter #40 BUY 2500 AAPL @ 190.05
[  5.363] MAKER  <- executed 1000 @ 190.05
[  5.363] MAKER  <- executed 1500 @ 190.05
[  5.363] TRADER <- accepted #40 (order ref 31)
[  5.363] TRADER <- executed #40 1000 @ 190.05 (removed liquidity)
[  5.363] TRADER <- executed #40 1500 @ 190.05 (removed liquidity)
[  5.801] TRADER -> enter #41 BUY 2500 AAPL @ 190.05
[  5.801] TRADER <- REJECTED #41: symbol position limit (0x0102)

[  6.239] == 6. kill switch: cancel everything, block new orders, re-enable
[  6.239] TRADER -> KILL SWITCH (disable order entry)
[  6.240] TRADER <- order entry disabled: kill switch on
[  6.240] TRADER <- canceled #4 300 shares (reason U)
[  6.240] TRADER <- canceled #8 10 shares (reason U)
[  6.240] TRADER <- canceled #9 10 shares (reason U)
    ... 17 more like these ...
[  6.240] TRADER <- canceled #27 10 shares (reason U)
[  6.678] TRADER -> enter #43 BUY 100 AAPL @ 190.00
[  6.678] TRADER <- REJECTED #43: kill switch (0x0101)
[  7.116] TRADER -> enable order entry
[  7.116] TRADER <- order entry enabled
[  7.555] TRADER -> enter #45 SELL 100 AAPL @ 189.95
[  7.555] TRADER <- accepted #45 (order ref 32)

final: sent 43, accepted 28, rejected 15, fills 8 (9000 shares), canceled 21
  AAPL  position   9000 / limit 10000
  MSFT  position      0 / limit 10000
  NVDA  position      0 / limit 10000
rejects by reason:
  0x0026 fat finger (price collar)    1
  0x0029 order rate limit             10
  0x0030 max notional                 1
  0x0031 max order size               1
  0x0101 kill switch                  1
  0x0102 symbol position limit        1
```

### Compared with the projects studied

These are the public projects read for design ideas (licences and what was taken are in the learning guide). Each is judged from its README and headers, not by running it.

- ArkaKhorchidian's [Pre-Trade-Risk-Gateway](https://github.com/ArkaKhorchidian/Pre-Trade-Risk-Gateway) and [OUCH-Order-Entry-Client-Simulator](https://github.com/ArkaKhorchidian/OUCH-Order-Entry-Client-Simulator), plus a FIX parser and router: they cover FIX 4.2, which this project does not speak at all, and an automatic kill switch on reject storms, which this one does not have. This project puts risk and OUCH in one gateway in front of a real matching engine, with replay after reconnect, a kill switch that cancels resting orders, and a property test over the risk limits.
- [OptiTrade-Engine](https://github.com/Harsh-ryUk/OptiTrade-Engine): covers ITCH plus OUCH 4.2, fuzz targets for its decoders, and a risk-reducing exemption. This project targets OUCH 5.0 with SoupBinTCP framing, sessions and recovery over real TCP, and has no fuzzer (the property test and the malformed-frame tests are the substitute).
- [hft-subsystems-public](https://github.com/sushantpadha/hft-subsystems-public): a wider system (separate entry gateway, sequencer and exit gateway processes, and a firm-side risk gateway whose reference price follows the live best bid and offer). This project is one process with a static reference price, but its protocol layer follows the NASDAQ specs byte for byte and it measures its own latency.

### Limitations

- Reference prices for the collar are static values from the config, not the live book or a feed.
- One process, one machine. Busy-polling uses a full core per connected session, so the design suits a few sessions, not hundreds.
- OUCH subset: no Modify (`M`), Mass Cancel or appendage options (minimum quantity, max floor, and so on are validated and ignored). Replace keeps book priority when it only reduces size at the same price (that is the existing book's behaviour) and ignores a change of time in force to IOC. One replace in flight per order; a second gets "Replace Not Allowed".
- Positions are tracked per account in the gateway only; there is no clearing, no buying-power or credit check beyond notional per order, and no risk-reducing exemption (an order that would only shrink a position is still checked against the position limit).
- The journal is a bounded ring: a client that reconnects asking for a message that has already been overwritten is rejected rather than replayed. A login asking for a sequence number beyond the next one is rejected too. One connection per account; a second login is rejected while the first is connected.
- Cancel on disconnect is always on.
- The benchmark numbers are from one laptop without frequency pinning, and loopback is not a network.
