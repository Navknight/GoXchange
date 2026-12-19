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
| `./build/bench_queue` | Throughput and one-way latency of the SPSC queue, an unpadded copy (false sharing), a mutex queue and the MPSC queue. |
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

### Synthetic benchmark (not market data)

`itch_synth --symbols 1000 --messages 20000000 --seed 1`, then `itch_replay data/synth_itch.bin --core 2 --passes 3`. AMD Ryzen 5 220, g++ 16.2 with the repo's Release flags (`-O3 -march=native`), one pinned core. The stream has 20,000,000 messages, 1000 symbols and about 200,000 live orders. Each message picks a uniformly random live order, which is harder on the cache than a real feed, where activity clusters on recent orders near the touch. The numbers below come from two consecutive runs.

| Metric | Run 1 | Run 2 |
|---|---|---|
| Throughput (batch) | 5.71 M msgs/s, 175.1 ns/msg | 5.74 M msgs/s, 174.1 ns/msg |
| Per msg (perf) | 603 cycles, 294 instr, 17.2 cache misses | 597 cycles, 294 instr, 17.3 cache misses |
| Latency mean / p50 / p99 / p99.9 | 282 / 261 / 672 / 1,946 ns | 282 / 261 / 682 / 1,936 ns |
| Peak RSS (incl. 616 MiB mmap'd file) | 717.7 MiB | 717.6 MiB |
| Anon RSS, books alive | 98.3 MiB | 98.3 MiB |
