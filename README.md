# GoXchange

A limit order book and matching engine written in Go (gRPC server + Binance depth replay) and C++20 (low-latency LOB, lock-free queues, NASDAQ ITCH 5.0 feed handler, OUCH 5.0 / SoupBinTCP order-entry gateway, and tick-level backtester). Both engines support limit, market, IOC, and FOK orders, cancel, modify, and self-trade prevention with price-time priority.

## Go (`cmd/`, `internal/`)

- `cmd/engine`: gRPC matching engine on `127.0.0.1:50051` with streaming trades and book snapshots.
- `cmd/replay`: mirrors the live Binance depth stream into the engine (`-source binance -symbol btcusdt`).
- `cmd/monitor` / `cmd/capture`: terminal book view and market-data capture for offline replay.

```bash
go test -race ./...
go run ./cmd/engine
```

## C++ (`cpp/`)

Requires CMake 3.20+, a C++20 compiler, and GoogleTest.

```bash
cd cpp
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/lob_tests
./build/gw_tests
```

Sanitizer builds (`-DLOB_SANITIZE=ON` for ASan+UBSan, `-DLOB_TSAN=ON` for TSan):

```bash
cmake -B build-asan -DLOB_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug && cmake --build build-asan -j
cmake -B build-tsan -DLOB_TSAN=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-tsan -j
```

### Components

- **Order Book (`include/lob/order_book.hpp`, `engine.hpp`)**: single-threaded matching engine with a fixed-size object pool (`object_pool.hpp`), intrusive FIFO per price level, sorted price vector, and generation-checked order IDs. Validated differentially against a `std::map` reference book.
- **Lock-Free Queues (`include/lob/spsc_queue.hpp`, `mpsc_queue.hpp`)**: cache-line-padded bounded ring buffers (`SpscQueue` with cached producer/consumer indices; Vyukov bounded `MpscQueue`).
- **ITCH 5.0 Feed Handler (`include/itch/`, `tools/itch_replay.cpp`)**: zero-copy mmap'd NASDAQ TotalView-ITCH 5.0 decoder (`S`, `R`, `A`, `F`, `E`, `C`, `X`, `D`, `U`, `P`) rebuilding per-symbol books with an open-addressing order map.
- **OUCH 5.0 / SoupBinTCP Gateway (`include/gw/`, `tools/gw_server.cpp`, `gw_load.cpp`)**: TCP order-entry gateway with pre-trade risk checks (max order size, max notional, fat-finger price collar, per-symbol and total position limits, token-bucket rate limit), kill switch, and sequence-number replay on reconnect.
- **Backtester (`include/bt/`, `tools/backtest.cpp`)**: tick-level passive-strategy backtester over ITCH 5.0 captures with queue-position fill tracking, configurable order/cancel latency, and mark-outs.

## Benchmarks

Measured on AMD Ryzen 5 220 (Zen 4, Linux, g++ 16.2 `-O3 -march=native`, pinned cores):

- **Order Book (5m BTCUSDT replay, ~125k ops)**: add p50 80 ns / p99 863 ns; cancel p50 70 ns / p99 913 ns; match (IOC) p50 20 ns / p99 50 ns.
- **Lock-Free Queues (`bench_queue`, 1024 slots, 8B items)**: `SpscQueue` 332 M items/s (vs 148 M for `boost::lockfree::spsc_queue` and 151 M unpadded); `MpscQueue` 143 M items/s (1P) / 14.0 M items/s (4P).
- **ITCH 5.0 Replay (NASDAQ 12302019, 268.7M msgs, 8.25 GB)**: 4.99 M msgs/s (200.3 ns/msg batch, p50 190 ns / p99 853 ns), zero anomalies.
- **OUCH Gateway (`bench_gateway`, `gw_load`)**: in-process inline enter p50 240 ns (threaded 471 ns), cancel p50 50 ns (threaded 260 ns); loopback TCP round-trip p50 10.8 µs at ~230k msgs/s.

## Limitations

- Gateway reference prices for the fat-finger collar are static config values; one busy-polling thread per connected session.
- OUCH subset omits Modify (`M`), Mass Cancel, and appendage execution options; journal is a fixed-size ring.
- Backtester models a single venue with constant latency and no market impact.
