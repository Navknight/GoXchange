# Learning path: the order-entry gateway

This is a study guide for the order-entry gateway in `cpp/include/gw/`, `cpp/tools/gw_*.cpp` and `cpp/bench/bench_gateway.cpp`. It explains each idea in plain words, in the order it is easiest to learn, and points to the code that implements it. The README's "Order-entry gateway" section has the commands and the results, and `docs/DEMO.md` walks through the demo.

Read it with the code open. Each section ends with "In the code" and "Try this".

## 0. The map

| File | What it does |
|---|---|
| `cpp/include/gw/wire.hpp` | Big-endian put/get helpers, space-padded alpha fields, symbol keys. |
| `cpp/include/gw/soupbin.hpp` | SoupBinTCP 3.00 framing: packet split, login request/accept/reject, heartbeats. |
| `cpp/include/gw/ouch.hpp` | OUCH 5.0 codec: decode client messages in place, encode the gateway's answers (and the reverse for the client). |
| `cpp/include/gw/risk.hpp` | Pre-trade risk: limits, reject codes, the token bucket, worst-case position exposure. |
| `cpp/include/gw/exchange.hpp` | The exchange side: one `lob::OrderBook` per symbol (the existing matching engine), driven by `Command`s and producing `Event`s. |
| `cpp/include/gw/session.hpp` | One trading account: OUCH order lifecycle, risk calls, the kill switch, and the journal of sequenced messages. |
| `cpp/include/gw/server.hpp` | The TCP gateway: accept thread, one pinned busy-polling thread per session, one engine thread, the queues between them. |
| `cpp/include/gw/client.hpp` | A SoupBinTCP/OUCH client used by the tools and the end-to-end tests. |
| `cpp/tools/gw_server.cpp`, `gw_dash.cpp`, `gw_load.cpp` | Gateway process, terminal dashboard with a scripted demo, loopback load generator. |
| `cpp/bench/bench_gateway.cpp` | In-process latency per order, risk on vs off, one thread vs the real thread layout. |
| `cpp/tests/gw_*_test.cpp` | Byte-level protocol tests, risk boundaries and a property test, session lifecycle, end-to-end over loopback TCP. |
| `cpp/tools/gw_bugs.sh` | Builds three deliberately broken versions and checks that the tests catch each. |

## 1. The order lifecycle

A trading firm does not talk to the matching engine directly. It sends orders to the exchange's order-entry gateway, which checks them and passes them on. Everything that happens to an order comes back as a message from the gateway:

1. The client sends **Enter Order**: buy or sell, how many shares, which symbol, what price, how long it may live (time in force: the day, or IOC, "immediate or cancel").
2. The gateway answers **Accepted** (it is now live, here is the exchange's order reference) or **Rejected** (with a reason code; nothing happened).
3. While live, the order may trade: each trade is an **Executed** message with the shares and the price. An order can be executed several times.
4. The client may send **Replace** (new size and/or price; the old order dies and a new one takes its place, answered by **Replaced**) or **Cancel** (answered by **Canceled**, with the number of shares taken off).
5. The order ends when it is fully executed or canceled. An IOC order that does not trade at once is canceled at once.

The client names each of its orders with its own number (in OUCH, the UserRefNum), so it can match answers to requests before it knows the exchange's reference.

- In the code: `Account::enter`, `replace`, `cancel` in `session.hpp` handle requests; `Account::onEvent` turns engine events into OUCH answers. `Matcher::process` in `exchange.hpp` drives the existing `lob::OrderBook`. A stale cancel (for an order that already finished) is silently ignored, as the spec says.
- Try this: run the demo (`docs/DEMO.md`) and follow one UserRefNum from "enter" to "accepted" to "executed".

## 2. OUCH 5.0 message types

OUCH is NASDAQ's binary order-entry protocol. Every message starts with a one-byte type, and every field sits at a fixed offset with a fixed size: integers are big-endian, text is ASCII padded with spaces, prices are integers with four implied decimals (190.05 is 1,900,500). There are no delimiters and nothing to search for, so a decoder reads each field straight out of the receive buffer: this is "zero-copy fixed-offset parsing".

Messages implemented here (sizes without the optional appendage):

| From | Type | Message | Bytes |
|---|---|---|---|
| client | `O` | Enter Order | 47 |
| client | `U` | Replace Order | 40 |
| client | `X` | Cancel Order | 9 |
| client | `D` / `E` | Disable / Enable Order Entry (the kill switch) | 11 |
| client | `Q` | Account Query (next UserRefNum) | 1 |
| gateway | `S` | System Event | 10 |
| gateway | `A` | Order Accepted | 64 |
| gateway | `U` | Order Replaced | 68 |
| gateway | `C` | Order Canceled | 18 |
| gateway | `E` | Order Executed | 36 |
| gateway | `J` | Order Rejected | 29 |
| gateway | `G` / `K` | Disable / Enable Order Entry response | 19 |
| gateway | `Q` | Account Query response | 13 |

OUCH 5.0 lets messages carry optional "appendages" (tag-length-value fields such as a minimum quantity). The decoder checks that the appendage structure is well formed and then ignores the values.

Two rules from the spec that matter: a UserRefNum must be strictly greater than the last one the account used, and a message with a lower or repeated one is a resend and is ignored, not executed twice. A Cancel names the size the order should shrink to, so `0` means cancel it all.

- In the code: `ouch::decodeInbound` in `ouch.hpp` (a switch on the type byte, a length check, then reads at fixed offsets) and the `encode...` functions. `tests/gw_protocol_test.cpp` builds each message by hand, byte by byte, from the spec's tables, and compares.
- Try this: send an Enter Order one byte short (`Client::sendRaw`) and see the session drop (`Gateway.MalformedPacketDropsTheClient`).

## 3. SoupBinTCP: framing and heartbeats

TCP is a byte stream, not a message stream: one `recv` can return half a message, or three and a half. SoupBinTCP adds the boundaries. Each packet is a 2-byte big-endian length, then a type byte, then the payload. The reader collects bytes until it has the length, then until it has the whole packet, and keeps the rest for the next one.

Packet types used: `L` login request (username, password, requested session, requested sequence number), `A` login accepted, `J` login rejected (`A` not authorised, `S` session not available), `U` unsequenced data (client to gateway: OUCH requests), `S` sequenced data (gateway to client: OUCH answers), `H` server heartbeat, `R` client heartbeat, `O` logout, `Z` end of session.

Heartbeats tell each side the other is still alive when there is nothing to say. Each side sends one after a second of silence; the gateway drops a client that has said nothing for 15 seconds, and one that has not logged in within 30.

- In the code: `soup::nextPacket` (returns `Ok`, `NeedMore` or `Error`), `soup::parseLoginRequest`, and the frame loop in `Gateway::serve` (`server.hpp`). The client side is `Client::next` in `client.hpp`.
- Try this: `Gateway.HeartbeatsAndIdleTimeout` shortens the timers and checks both rules.

## 4. Sequence numbers and recovery

Every message the gateway sends inside a session gets the next sequence number, starting at 1 (the number is implied by order, not written in the packet). If the connection drops, the client reconnects and asks for the number of the first message it did not see. The gateway replays from there and then carries on live. Nothing is lost, and the client never processes a message twice.

That needs the gateway to keep what it sent. Here each account has a **journal**: a ring of fixed 72-byte slots indexed by sequence number. It is both the outbox (the session thread writes it to the socket) and the replay source. A login asking for a number that has already fallen out of the ring, or one beyond the next, is rejected.

FIX, the text protocol most of the industry uses, does the same job differently: each message carries its sequence number (tag 34), a receiver that sees a gap sends a ResendRequest (35=2), and the sender replays, replacing administrative messages with a SequenceReset-GapFill (35=4). A number lower than expected without the possible-duplicate flag (43) is a serious error, and the session is logged out.

- In the code: `Journal` in `session.hpp`; `Gateway::login` checks the requested number; `Gateway.ReconnectReplaysWhatWasMissed` disconnects in the middle of trading, reconnects from a chosen number, and checks the replayed bytes.
- Try this: shrink `journalSlots` in a test config and log in asking for sequence 1 after many messages: you get `J` with reason `S`.

## 5. Pre-trade risk and why it sits on the hot path

SEC Rule 15c3-5 (the market access rule) makes a broker that gives customers access to an exchange put risk controls in front of every order: reject orders that would exceed credit or capital limits, and orders that are erroneous because of their price or size. The controls must run *before* the order reaches the market, under the broker's direct and exclusive control. So they are on the path of every order, and every nanosecond they cost is added to every order's latency.

Checks here, in the order they run, each with its own reject code:

| Check | Rule | Code |
|---|---|---|
| Max order size | shares ≤ limit | 0x0031 |
| Max notional | shares × price ≤ limit | 0x0030 |
| Reference price known | a reference exists for the symbol | 0x0001 |
| Price collar (fat finger) | price within ±N basis points of the reference | 0x0026 |
| Per-symbol position | worst case position in the symbol stays within the limit | 0x0102 |
| Total position | sum of worst cases over symbols stays within the limit | 0x0020 |
| Order rate | a token bucket: a steady rate per second with a burst allowance | 0x0029 |
| Kill switch | order entry is disabled | 0x0101 |

"Worst case" means: if every open buy order filled, or if every open sell order filled, how big could the position get? An accepted order reserves its full size at once, so a burst of orders cannot each pass the limit alone and breach it together. Executions move shares from "open" to "position"; cancels release the reservation. A replace in flight reserves the larger of the old and new sizes until the engine answers.

The token is spent last, so a rejected order does not use up the rate budget. Cancels are never blocked by risk, by the rate limit or by the kill switch: taking risk off must always work.

Why it is cheap: the limits and positions live in the session thread's own memory (no locks, no atomics), the checks are a handful of integer comparisons on cache-resident data, and products are bounded (price below 2·10⁹, shares below 10⁶) so 64-bit math cannot overflow. The benchmark measures the checks alone at about 5 ns per order, which is below the noise of the full per-order path.

- In the code: `RiskState::check`, `fill`, `release`, `TokenBucket` in `risk.hpp`; called from `Account::enter` and `replace`. Tests: `tests/gw_risk_test.cpp` puts each limit at exactly its value and one past it, and `RiskProperty.NoAcceptedOrderEverBreachesALimit` sends two million random orders, replaces and cancels and checks, from the answers alone, that no accepted order ever broke a limit.
- Try this: build with `-DGW_BUG=1` (the per-symbol check rejects exactly at the limit) and watch the boundary tests fail; `tools/gw_bugs.sh` does all three bugs.

## 6. The kill switch

A kill switch stops a trading system that has gone wrong. Two things must happen together: every resting order is canceled (so the firm's exposure stops growing when the market moves), and new orders are rejected until a person turns it off.

The account version is OUCH's own Disable Order Entry (`D`): the gateway answers `G`, cancels every live order of the account with reason `U`, and rejects new orders with 0x0101 until `E`. A gateway-wide switch (SIGUSR1 to `gw_server`) does the same for every account and overrides a client's `E`.

The order of the answers matters: the `G` response is journaled before the cancels, so a client reading the stream knows why its orders are going away.

- In the code: `Account::kill` and `cancelAll` in `session.hpp`; the global flag is an atomic read by each session thread in `Gateway::serve`. Tests: `Session.KillSwitchCancelsRestingAndBlocksNew`, `Gateway.KillSwitchPullsRestingOrders`, `Gateway.GlobalKillSwitch`. Bug 2 (`-DGW_BUG=2`) blocks new orders but leaves resting ones; six tests catch it.
- Try this: in `gw_dash`, post a few bids with `p`, then press `k`.

## 7. Threads: one pinned thread per session

The gateway runs three kinds of threads:

- **Accept thread**: waits for connections and hands each one to a new session thread.
- **Session thread** (one per connected account), pinned to a core and busy-polling a non-blocking socket: frames, decodes, runs risk, and pushes `Command`s to the engine; pops `Event`s back, turns them into OUCH answers in the journal, and writes them out.
- **Engine thread**, pinned: pops commands from one multi-producer queue (`lob::MpscQueue`) and runs the existing order books; pushes events to each account's single-producer queue (`lob::SpscQueue`).

Why one thread per session, rather than one thread for all sockets with `epoll`: each account's state (risk, open orders, journal) is touched by exactly one thread, so it needs no lock, and nothing else ever shares that core's cache. Busy-polling avoids the micro-seconds a sleeping thread takes to wake up. The cost is a whole core at 100% for each connected session, which does not scale to hundreds of accounts on a laptop; a real exchange spreads sessions over many machines, and a firm-side gateway typically has only a few sessions.

Disconnecting cancels every live order of the account ("cancel on disconnect"), so a crashed client does not leave orders in the market.

- In the code: `Gateway::acceptLoop`, `serve`, `engineLoop` in `server.hpp`; `lob::pinThisThread` from `engine.hpp`. The whole test suite passes under ThreadSanitizer.
- Try this: compare the `inline` and `threaded` rows of `bench_gateway`: the difference is the cost of two queue hops between cores.

## 8. Measuring it

Two different questions, two tools:

- **Gateway-internal latency** (`bench_gateway`): from a SoupBinTCP packet already in a buffer to the OUCH answer framed in the send buffer. Parse, risk, engine, encode. No system calls inside the timed region. This is the gateway's own cost.
- **Loopback** (`gw_load`): a real client over real TCP on the same machine. One order at a time gives a round trip; a window of orders in flight gives throughput. This adds two trips through the kernel's TCP stack, which costs far more than the gateway itself.

Neither is exchange wire latency: no network card, no switch, no cable, no kernel bypass.

## Where to go next

1. Take the reference price from the live book or an ITCH feed instead of a static config value (the hft-subsystems design does this from the best bid and offer).
2. Add a risk-reducing exemption: let an order through the position check if it can only shrink the position.
3. Batch socket writes and reads with `recvmmsg`, or try a kernel-bypass stack, and see how much of the loopback round trip goes away.
4. Mass cancel and modify (OUCH `M`), and the OUCH appendages (minimum quantity, max floor).
5. An automatic kill switch on a storm of rejects, as Pre-Trade-Risk-Gateway does.

## Sources studied

Nothing below was copied. Peer code was read (READMEs and headers) only to understand design choices; the implementation here was written for this repo. Reference repositories were shallow-cloned into a scratch directory outside this repo, and none of their scripts were run.

| Source | Licence | What was taken from it |
|---|---|---|
| NASDAQ OUCH 5.0 specification, https://www.nasdaqtrader.com/content/technicalsupport/specifications/TradingProducts/OUCH5.0.pdf | NASDAQ document | Every message layout, field offset and size (section 2); the UserRefNum resend rule; cancel quantity as the new intended size; the Appendix C reject codes (section 5); Disable/Enable Order Entry (section 6). |
| NASDAQ SoupBinTCP 3.00 specification, https://www.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/soupbintcp.pdf | NASDAQ document | Packet framing, login and reject codes, heartbeat and timeout rules, sequence numbers and replay at login (sections 3 and 4). |
| SEC Rule 15c3-5, 17 CFR 240.15c3-5, https://www.law.cornell.edu/cfr/text/17/240.15c3-5 | US federal regulation (public domain) | What pre-trade controls must reject, that they run before the order reaches the market, and direct and exclusive control (section 5). |
| Cboe Titanium U.S. Options FIX specification, "Session protocol: message recovery", https://www.cboe.com/document/tech-spec/content/technical-specifications/cboe-titanium-u.s.-options-fix-specification/implementation-issues/common-session-level-issues/financial-information-exchange-protocol--session-protocol--message-recovery | Cboe document | FIX sequence-gap handling: ResendRequest, SequenceReset-GapFill, too-low sequence numbers (section 4). The FIX Trading Community's online specification pages returned errors when read, so the FIX tag numbers (34, 35, 43) are from general knowledge of the protocol. |
| ArkaKhorchidian/Pre-Trade-Risk-Gateway, https://github.com/ArkaKhorchidian/Pre-Trade-Risk-Gateway | MIT | Cancels never blocked by risk; reserving worst-case exposure at check time; an in-flight replace reserving the larger of old and new; spending the throttle token last; integer token arithmetic; failing closed (section 5). Its automatic kill switch on reject storms was not adopted. |
| ArkaKhorchidian/OUCH-Order-Entry-Client-Simulator, https://github.com/ArkaKhorchidian/OUCH-Order-Entry-Client-Simulator | MIT | A per-account journal used as the replay source (section 4); the cancel-quantity and UserRefNum rules as a cross-check of the spec; a byte-by-byte reassembly test; the busy-poll vs blocking trade-off (section 7). |
| ArkaKhorchidian/FIX-Protocol-Parser-Order-Router and outbound-gateway | MIT | Looked at for scope only; not read in depth, nothing taken. |
| Harsh-ryUk/OptiTrade-Engine, https://github.com/Harsh-ryUk/OptiTrade-Engine | MIT | The order of risk checks (cheap static checks before stateful ones); the rate budget spent only by admitted orders; overflow-safe notional math; fuzzing the decoders (here a property test instead). Its risk-reducing exemption was not adopted. |
| sushantpadha/hft-subsystems-public, https://github.com/sushantpadha/hft-subsystems-public | No licence (all rights reserved); read for ideas only | The exchange split into entry gateway, sequencer and exit gateway (here: session thread, engine thread, journal); a firm-side risk gateway taking its reference from the best bid and offer (listed under "Where to go next"); the trade-off of a fixed-window rate limit (here a token bucket instead). |
