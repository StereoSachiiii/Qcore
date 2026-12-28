# QuantCore architecture

QuantCore separates trading code into a reusable C++23 library, `libqcore`, and three thin executable engines: `qengine-backtest`, `qengine-live`, and `qsim-exchange`. This document explains why the architecture makes that split, how data moves through the engines, and which component owns each piece of state. For lookup tables, wire offsets, and target budgets, read [the QuantCore architecture reference](reference.md). For the migration endstate and phase gates, read [migration.md](migration.md).

## Why the library comes first

The legacy `hft-engine` repository puts networking, order books, strategy logic, and a hardcoded list of 104 tickers into one executable. That layout creates four concrete problems:

- `src/core/engine.hpp` includes Linux `<bpf/bpf.h>` and `<xdp/xsk.h>` unconditionally. You cannot compile local tests or shared-memory tools on macOS, Windows, or a Linux host that lacks `libxdp`.
- `ITCHParser::interest_mask_` and `OrderBookManager::dispatch_` are mutable process-global statics. You cannot run two independent backtest instances in one process.
- The codebase has no offline deterministic backtester. Strategy code cannot run against historical captures before live deployment.
- `market_feeder`, `hft_engine`, and the strategy share headers across process and engine boundaries. A change to one coupling point rebuilds and retests everything.

Building `libqcore` first fixes these problems. Layers 0 through 2 depend only on ISO C++23. You can build and test codecs, order books, risk checks, accounting, and simulation on any developer machine or CI runner without root access, hugepages, or a physical NIC.

The same `StrategyConcept` type compiles unchanged into `qengine-backtest` and `qengine-live`. This is a shared strategy source guarantee, not a single-binary claim. Both engines use the same risk gate, order manager, and ledger code. Only the clock, market-data transport, order gateway, and queue model change between replay and production.

## One execution pipeline

Both engines instantiate `TradingPipeline<Clock, Transport, Gateway, QueueModel, Strategy>`. The pipeline owns the step order so live and backtest cannot drift:

1. Read time from `Clock::now_ns()`.
2. Receive one market-data frame from `Transport::poll_rx(...)` or one scheduled event from the simulation event queue.
3. Decode the event and apply it to `InstrumentRegistry`, `OrderBookShard`, and `OfiSignalEngine`.
4. Update `PortfolioLedger` marks when the mid price changes.
5. Invoke the strategy callbacks for the event in a fixed order: `on_trading_state`, `on_book_update`, then `on_trade`.
6. When the strategy calls `OrderGatewayConcept::send_new`, `send_replace`, or `send_cancel`, the gateway adapter runs `PreTradeRiskGate` synchronously, then updates `OrderManager`, then calls the concrete wire gateway or simulated gateway.
7. Process each inbound execution report through `OrderManager`, then `PortfolioLedger`, then `Strategy::on_exec_report`.
8. Push journal records, logs, and histogram updates to outbound SPSC rings for the backend thread.

The strategy never calls `Ouch5Codec` or `SimulatedExchange` directly. The gateway adapter is part of the pipeline, so both engines apply the same pre-trade checks and order state transitions.

`qengine-backtest` supplies `SimClock`, a replay transport, `SimOrderGateway`, and a queue model. `qengine-live` supplies `TscClock`, `PacketTransportConcept`, and `SoupBinTcpGateway`. A strategy that takes `StrategyConcept` cannot tell which pair it runs under.

## Why compile-time concepts replace virtual dispatch

A library split fails in low-latency trading if module boundaries add indirect function calls. Virtual functions, `std::function`, and dynamic `.so` plugins block compiler inlining and consume branch target buffer entries on every tick.

QuantCore defines every hot-path boundary as a C++23 concept in `libs/qcore/include/qcore/`. `TradingPipeline`, `LiveTradingEngine`, and `BacktestEngine` take their transport, gateway, queue model, clock, and strategy as template parameters. With `-flto` link-time optimization, the compiler flattens the full tick-to-wire call chain into one inline instruction stream.

The trade-off is longer template compile times. QuantCore limits that cost by moving cold-path code into static `.cpp` translation units. Session state machines, CLI parsers, hugepage setup, and logging backends compile once instead of per template instantiation.

## Time has one owner

Only the clock policy reads hardware time. `TscClock` calibrates the invariant TSC at startup and converts `__rdtscp` cycles to nanoseconds. `SimClock` returns simulated nanoseconds from the event queue. Every other module receives `TsNs` as an argument.

`TokenBucketLimiter` consumes the pipeline timestamp. It does not call `__rdtscp` itself. This keeps backtest replay deterministic and lets live and backtest parity tests match latency in one unit. `PreTradeRiskGate` and the feed watchdog compare feed timestamps against the pipeline clock.

## Why one core owns one shard

Cross-core queues are expensive in sub-microsecond paths. Passing a message across two pinned cores triggers cache-coherency traffic and adds cache-line transfers per round trip. The exact cost depends on the CPU and the queue implementation, so the design treats any cross-core hop in the order path as too expensive.

QuantCore follows the Single-Writer Principle. Each symbol shard runs on one isolated physical CPU core, such as Core 1. That thread owns packet receive, ITCH 5.0 decode, order book mutation, signal calculation, strategy execution, pre-trade risk checks, order state updates, ledger updates, and OUCH 5.0 encoding. No locks exist on that core.

All non-critical work moves off the hot core:

- Core 0 handles OS interrupts and runs the Unix socket control listener for `qengine-live`. That thread writes risk limit snapshots through a wait-free `SeqLock` and sets the atomic kill-switch request flag.
- Core 2 drains per-thread single-producer single-consumer rings from the hot core. Core 2 formats Quill logs, aggregates `HdrHistogram` buckets, writes the append-only order journal, and runs feed watchdogs.
- Core 3 runs `qsim-exchange` during local tests and simulation. It exchanges UMEM descriptors over `SharedDmaTransport`.
- Horizontal scaling partitions symbols by stock locate across multiple NIC receive queues. Each receive queue maps to its own isolated hot core with no shared mutable state between shards.

## State ownership

Each mutable state has one writer on the hot shard.

| State | Owner | Writers | Readers |
| --- | --- | --- | --- |
| Session sequence and phase | `SoupBinTcpSession` or `MoldUdp64Framer` | Shard thread | Pipeline, feed watchdog through published state |
| Instrument symbols, locates, trading states | `InstrumentRegistry` | Shard thread | `OrderBookShard`, `PreTradeRiskGate`, strategy |
| Resting orders, price levels, book ladders | `OrderBookShard` and shard pools | Shard thread | Strategy, signals, `PreTradeRiskGate` |
| Order FSM, pending exposure, `UserRefNum` allocation | `OrderManager` | Shard thread | `PreTradeRiskGate`, `PortfolioLedger`, strategy through execution reports |
| Confirmed positions, cost basis, realized and unrealized PnL | `PortfolioLedger` | Shard thread | Strategy reports, backend journal |
| Risk limit values | Control thread | Control thread through `SeqLock<RiskLimits>` | Shard thread copies one snapshot per order check |
| Kill-switch request | Control thread | Control thread sets atomic flag with release ordering | Shard thread polls with acquire ordering |
| Engine mode `RUNNING`, `CANCEL_ONLY`, `KILL_SWITCH_TRIPPED` | Shard thread | Shard thread only | Control queries through published snapshot, backend journal |
| Journal and log records | Backend thread | Hot shard pushes to SPSC ring, backend writes file | Recovery code at startup |

The control thread cannot change engine mode directly. It requests a mode change through the kill-switch flag or a symbol state update. The shard thread performs the transition and emits cancel-all orders. This keeps one writer for engine mode and avoids a race between two threads emitting cancels.

## Failure behavior

The hot path never blocks. Each asynchronous boundary has a defined action when full:

| Condition | Action |
| --- | --- |
| Telemetry SPSC ring full | Drop the log record, increment a drop counter, and keep trading. |
| Journal SPSC ring full | Set `AUDIT_BACKPRESSURE`, transition the shard to `CANCEL_ONLY`, and alert the control socket. Trading resumes only after the backend confirms journal drain and reconciliation. |
| Feed timestamp exceeds `feed_timeout_ms` | Transition the shard to `CANCEL_ONLY` and request cancel-all orders. |
| MoldUDP64 or SoupBinTCP sequence gap | Stop processing the gapped stream, enter recovery, and transition to `CANCEL_ONLY` if recovery does not complete within the watchdog interval. |
| Unrecoverable book invariant, such as an order delete for a missing reference or a crossed book | Transition to `KILL_SWITCH_TRIPPED`, emit cancel-all orders, and record the event. |
| Order map, order pool, level pool, or ladder arena full | Treat the shard as unresolvable. Transition to `CANCEL_ONLY` and alert. A partial book cannot support safe quoting. |
| Invalid configuration or failed startup reconciliation | Refuse to start or stay in `CANCEL_ONLY`. |

Shard sizing is fixed at configuration load. `FlatOrderMap`, `SlabPool`, and per-book ladder arenas allocate once during shard initialization. The configuration must size them for peak orders, price levels, and active books. Exhaustion is an emergency state, not a dynamic growth path.

## Why the order book uses flat ladders and shared pools

In `hft-engine`, every active `OrderBook` allocates one 19.51 MiB `OrderBookMemory` block. That block holds two 262,144-slot hash arrays totaling 4.00 MiB and two 1,000,000-entry `PriceLevel*` tables totaling 15.26 MiB. Combined with the 263.21 MiB baseline order and level pools, 104 symbols commit 2,292.43 MiB. That footprint is 191.0 times larger than a 12 MiB L3 cache. Scaling to 500 symbols commits 10,019.07 MiB across 5,010 hugepages of 2 MiB each and triggers constant TLB and cache evictions.

QuantCore replaces those sparse per-symbol structures with three compact layouts:

- `OrderBook` stores bids and asks in two contiguous sorted `FlatLadder` arrays of 16-byte `{price_ticks, PriceLevel*}` entries. The best price sits at `back()`. Bids sort in ascending order, and asks sort in descending order. Best-quote reads, inserts, and deletes at the top of the book run in O(1) at the array tail without shifting memory.
- `OrderBook` stores prices as signed 64-bit `int64_t` ticks with no fixed price window. The legacy book subtracted 500,000 ticks from the opening price using unsigned arithmetic. That subtraction underflowed for any stock under $50.00 and dropped quotes outside a $100 window. Signed 64-bit ticks cover the full ITCH 5.0 domain from $0.0001 to $200,000.0000 with no recentering.
- One shard-scoped `FlatOrderMap` and one shard-scoped `SlabPool` serve all symbols on a core. `FlatOrderMap` packs `{uint64_t key, OrderNode* value}` into 16-byte inline slots so four probe slots fit in one 64-byte cache line. It enforces a hard 70% load cap to prevent dynamic rehashing spikes and uses `UINT64_MAX` as the empty sentinel so order ID `0` remains valid.

`qcore::book` depends on domain event types in `qcore::core`, not on `qcore::codecs`. Decoders translate wire messages into domain events. The pipeline applies events to the book. A venue codec change does not change the book target or its dependency graph.

Modeled steady-state memory for 500 symbols with 500,000 live orders and 100,000 active levels drops from 10,019.07 MiB to 56.27 MiB. That footprint fits in 29 hugepages of 2 MiB each. The target SLO allows up to 64 MiB.

## Why accounting uses exact 128-bit integer arithmetic

Floating-point weighted averages caused sign-inversion and unit-scaling bugs in `hft-engine`. `Position::update_on_fill` flipped sign on partial closes, and `PnLTracker` divided by `10000.0` while test inputs used dollar floats.

`PortfolioLedger` stores `net_qty` as `int64_t`, cost basis as `__int128` share-ticks, and realized PnL as `__int128` share-ticks inside a 64-byte `PositionRecord`. Every addition, partial close, full close, and sign-flipping reversal runs in exact integer math with zero rounding drift. When a symbol mid-price changes, `PortfolioLedger` updates portfolio unrealized PnL in O(1) by subtracting the cached symbol delta instead of allocating a temporary `std::vector` per tick.

## Why risk checks and order state run fail-closed

`hft-engine` declared a token-bucket rate limiter that never rejected orders, and it updated filled position counts on transmit enqueue instead of waiting for exchange execution reports.

QuantCore separates pending exposure from confirmed inventory in `OrderManager`. Entering `PENDING_NEW` reserves pending buy or sell quantity before wire encoding. Only an inbound OUCH 5.0 type `E` execution message moves pending quantity into `PortfolioLedger`. A type `C` cancel message or type `J` reject message releases unexecuted exposure. `OrderManager` allocates day-unique `UserRefNum` values per channel so strategy code never chooses wire identifiers.

`PreTradeRiskGate` validates every order synchronously before wire encoding. It checks the kill switch, symbol halt state, maximum order size, 128-bit notional limit, projected worst-case position combining filled and pending quantity, best-quote fat-finger collar, self-trade prevention, and a fixed-point token bucket driven by the pipeline timestamp. Any uncalibrated quote, halted symbol, stale feed, audit backpressure, or breached daily stop-loss transitions the engine into `CANCEL_ONLY` or `KILL_SWITCH_TRIPPED` and causes `OrderManager` to emit cancel-all orders.

## Order entry transport and sessions

Market data and order entry use separate paths. `PacketTransportConcept` covers market-data frames received through AF_XDP, ef_vi, or SHM. Order entry uses a non-blocking byte stream from `qcore::transport_tcp`, OpenOnload or TCPDirect, or the loopback simulator.

`SoupBinTcpSession` and `Ouch5Codec` are pure byte framing and message codecs. They do not open sockets. The live shard polls the TCP driver in the same loop iteration as market-data receive, reads complete SoupBinTCP packets, decodes execution reports, and writes complete SoupBinTCP packets from the outbound queue. Socket setup and reconnect handling run on Core 0 and hand a connected descriptor to the shard. The shard never blocks on connect, read, or write.

This split keeps `qcore::codecs` portable and lets tests drive session state machines with byte arrays.

## Why backtesting uses dual-latency L3 queue models

Legacy `VirtualMatcher` ignored network latency and simplified queue priority. That gap produced optimistic backtest fills that did not hold in live trading.

`SimulatedExchange` in `libs/qcore/sim/` drives a deterministic single-threaded event loop with separate feed-arrival latency and order-entry latency. You choose one of three queue-position models at compile time:

- `L3FifoQueueModel` tracks exact market-by-order FIFO priority per price level. Quantity reductions keep priority, while quantity increases or price changes move the order to the queue tail.
- `RiskAdverseQueueModel` advances queue position strictly on trades and clamps depth drops to produce a conservative fill lower bound.
- `ProbQueueModel` attributes non-trade depth reductions between queue front and queue back using a power or logarithmic weighting curve. It subtracts cumulative trades to prevent double-counting.

`qengine-backtest` uses the same `TradingPipeline` as `qengine-live`. It swaps in `SimClock`, a replay transport, and `SimOrderGateway`. The risk gate, order manager, ledger, and strategy code are the same.

## Recording and crash recovery

The hot shard pushes order and fill records into an SPSC ring. Core 2 serializes them to a versioned append-only journal. Journal writes never run on the shard thread.

The journal records local intent and venue reports. It is not the authority for exchange state. At startup, `qengine-live` replays the journal into tentative state, then connects to the venue and reconciles against open orders and the drop-copy stream. Exchange state wins. Sequence gaps or unresolved differences keep the engine in `CANCEL_ONLY` and raise an alert. This rule works with an asynchronous journal that may lose its last buffered record in a crash.

## Architectural decisions and rejected alternatives

| ID | Decision | Adopted design | Rejected alternative | Reason |
| --- | --- | --- | --- | --- |
| ADR-01 | Repository layout | Modular `libqcore` CMake targets plus thin Layer 4 engines. | Monolithic executable (`hft-engine`). | Enforces shared strategy source across backtest and live runs, isolates Linux headers, and supports standalone fuzzing. |
| ADR-02 | Hot-path extension | C++23 concepts and template policies. | Virtual callbacks, `std::function`, or dynamic `.so` plugins. | Removes indirect call overhead and allows full cross-layer LTO inlining. |
| ADR-03 | Price ladder storage | Contiguous best-at-back `FlatLadder` arrays plus shared shard pools. | Sparse 15.26 MiB per-book pointer arrays or `std::map`. | Cuts modeled 500-symbol memory by 178.1 times, removes unsigned price underflow, and keeps top-of-book updates in L1 cache. |
| ADR-04 | Order lookup index | Shard-shared fixed-capacity 16-byte AoS `FlatOrderMap` capped at 70% load. | Per-book 4 MiB SoA arrays, `std::unordered_map`, or dynamic `absl::flat_hash_map`. | Fits four slots per cache line and eliminates dynamic rehash latency spikes. |
| ADR-05 | Ledger arithmetic | `int64_t` price ticks with `__int128` cost basis and PnL. | Floating-point averages with `10000.0` rescaling. | Eliminates unit-scaling bugs, rounding drift, and per-tick heap allocation. |
| ADR-06 | Cross-thread queues | Padded `SPSCQueue` with cached indices plus wait-free `SeqLock`. | Mutex queues, `memory_order_seq_cst`, or unpadded rings. | Prevents false sharing across cores and avoids blocking the hot thread. |
| ADR-07 | Kernel-bypass transport | `PacketTransportConcept` with Linux `AF_XDP` plus bundled eBPF redirect, and optional Solarflare ef_vi. | Hardcoded `AF_XDP` in `engine.hpp` without eBPF redirect. | Keeps Linux zero-copy runnable end to end while supporting Solarflare CTPIO as an optional build target. |
| ADR-08 | Observability | Quill per-thread SPSC deferred binary logging plus `HdrHistogram`. | Hot-path `std::cout` and fixed 100-microsecond direct-bucket histogram. | Keeps logging under 25 ns p50 and records full tails with Coordinated Omission correction. |
| ADR-09 | Engine composition | One `TradingPipeline` shared by backtest and live engines. | Separate backtest and live pipelines with different risk and OMS code. | Preserves decision parity and prevents risk logic from drifting. |
| ADR-10 | Time source | Clock policy passes `TsNs` to every module. | Modules call `__rdtscp` or read wall time directly. | Makes backtest deterministic and lets parity tests match latency. |
| ADR-11 | Session boundary | Pure framing state machines in `qcore::codecs`, socket polling in the shard loop through a driver. | Sockets inside codec classes. | Keeps codecs portable and testable with byte arrays, and avoids blocking syscalls on the hot core. |
| ADR-12 | Crash recovery | Journal provides tentative local state. Exchange reconciliation is authoritative. | Assume journal is lossless and treat it as truth. | Asynchronous cold-path journaling can lose the last buffer during a crash. |
