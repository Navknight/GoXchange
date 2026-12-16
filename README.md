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
