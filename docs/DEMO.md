# Gateway demo

Everything here runs on one machine over loopback TCP. Build first:

```bash
cd cpp
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
```

## 1. Start the gateway

```bash
./build/gw_server
```

It listens on 127.0.0.1:15000 with session `GOX1`, three accounts (`TRADER`, `MAKER`, `LOAD`, password `secret`) and three symbols with static reference prices. Flags change the port, pin threads (`--engine-core 4 --session-cores 6,8`), turn risk off (`--no-risk`) or change any limit (`--max-qty`, `--max-notional`, `--collar-bps`, `--max-pos`, `--max-total`, `--rate`, `--burst`; `./build/gw_server --help` lists them). `kill -USR1 <pid>` trips the gateway-wide kill switch, `kill -USR2 <pid>` releases it, Ctrl-C stops the gateway and prints per-account counts.

## 2. The dashboard

In a second terminal:

```bash
./build/gw_dash            # interactive
./build/gw_dash --demo     # scripted scenario, about 8 seconds
```

`gw_dash` logs in twice: as `TRADER` (the account on screen) and as `MAKER`, which posts offers so the trader's buys have something to trade with. The screen shows the gateway's order-entry state (ENABLED / KILLED), counts of orders sent, accepted, rejected, fills and cancels, each symbol's position, open buy and sell shares and the worst-case position as a bar against the per-symbol limit, the total against the total limit, rejects by reason, and the last messages both ways.

Interactive keys: `b` / `s` buy or sell 100 shares through the touch, `p` post a passive bid, `f` a fat-finger order 30% through the reference, `r` a burst of 30 orders, `1`-`3` pick the symbol, `c` cancel all, `k` kill switch (OUCH Disable Order Entry), `e` re-enable, `m` more maker liquidity, `q` quit.

If you give the gateway different limit flags, give `gw_dash` the same ones so its bars match what the gateway enforces. The dashboard does not read the limits from the gateway (OUCH has no message for that).

## 3. The scripted scenario as text

`--plain` prints the same scenario as a log instead of redrawing the screen:

```bash
./build/gw_dash --demo --plain
```

This is a real run against a freshly started `gw_server` with default flags. Times are seconds since the dashboard started. Repetitive lines are elided where marked with `...`; nothing else was changed.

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

What each step shows:

1. The maker rests 4 × 2,500 shares at 190.05.
2. A buy at the maker's price trades at once; a buy at 190.10 trades at the resting price (190.05), not its own limit; a bid below the market rests and is moved up by a replace.
3. Three erroneous orders, each rejected with its own code: 247.00 is 30% through the 190.00 reference (the collar is 5%), 8,000 shares is over the 5,000-share limit, and 2,700 × 190.05 = $513k is over the $500k notional limit.
4. After half a second (the bucket refills to its burst of 20), 30 orders arrive together: the first 20 are accepted, the other 10 rejected by the rate limit. Rejected orders do not use up tokens.
5. Buying 2,500 at a time: after three fills the position is 9,000, the resting bid from step 2 adds 300 open, and a fourth 2,500 would make the worst case 11,800 against the 10,000 limit, so it is rejected before it reaches the book.
6. The kill switch: the gateway confirms, cancels the trader's 21 resting orders (the 300-share bid and the 20 MSFT bids), rejects a new order, and after Enable accepts orders again.

The gateway's own counts after Ctrl-C (the trader's last order and the maker's remaining 1,000 shares are canceled when they disconnect, which is why the cancel counts are one higher than the dashboard's):

```
gw_server: SoupBinTCP/OUCH 5.0 on 127.0.0.1:15000 session GOX1
accounts: TRADER MAKER LOAD  (password "secret")
symbols: AAPL@190.00 MSFT@420.00 NVDA@130.00
risk: on  max qty 5000, max notional $500000, collar 500 bps, position 10000/symbol 25000 total, rate 50/s burst 20
kill switch: kill -USR1 <pid> (release: -USR2)

connections 2, login rejects 0, protocol errors 0, timeouts 0
TRADER  entered 42 accepted 27 rejected 15 executed 8 canceled 22 replaced 1 ignored 0
MAKER   entered 4 accepted 4 rejected 0 executed 8 canceled 1 replaced 0 ignored 0
LOAD    entered 0 accepted 0 rejected 0 executed 0 canceled 0 replaced 0 ignored 0
```

## 4. Load and latency

```bash
./build/gw_server --engine-core 4 --session-cores 6 --rate 100000000 --burst 100000000 &
./build/gw_load --orders 100000 --window 1 --core 8     # round trip, one order at a time
./build/gw_load --orders 1000000 --window 64 --core 8   # throughput, 64 orders in flight
kill -INT %1

./build/bench_gateway 1000000 2 4                       # in process, no sockets
```

`gw_load` needs the rate limit raised (or `--no-risk`); with the defaults most of its orders are rejected at 50 per second, and it says so. The README's gateway section has the results and what each number includes.

## 5. Tests and the injected bugs

```bash
./build/gw_tests                       # 63 tests, about 2 s
tools/gw_bugs.sh                        # builds GW_BUG=1, 2, 3 and lists the tests that catch each
```
