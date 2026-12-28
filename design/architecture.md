# QuantCore v2.0 architecture

QuantCore v2.0 separates trading code into a reusable C++23 library, `libqcore`, and three thin executable engines: `qengine-backtest`, `qengine-live`, and `qsim-exchange`. This document explains why the architecture makes that split and why each hot-path mechanism exists. For lookup tables, wire offsets, and target budgets, read [the QuantCore v2.0 architecture reference](reference.md).

## Why the library comes first

The legacy `hft-engine` repository puts networking, order books, strategy logic, and a hardcoded list of 104 tickers into one executable. That layout creates three concrete problems:

- `src/core/engine.hpp` includes Linux `<bpf/bpf.h>` and `<xdp/xsk.h>` unconditionally. You cannot compile local tests or shared-memory tools on macOS, Windows, or a Linux host that lacks `libxdp`.
- `ITCHParser::interest_mask_` and `OrderBookManager::dispatch_` are mutable process-global statics. You cannot run two independent backtest instances in one process.
- The codebase has no offline deterministic backtester. Strategy code cannot run against historical captures before live deployment.

Building `libqcore` first fixes all three problems. Layers 0 through 2 depend only on ISO C++23. You can build and test codecs, order books, risk checks, accounting, and simulation on any developer machine or CI runner without root access, hugepages, or a physical NIC.

The same `StrategyConcept` type compiles unchanged into `qengine-backtest` and `qengine-live`. Only the clock, transport, and order gateway change between replay and production.

## Why compile-time concepts replace virtual dispatch

A library split fails in low-latency trading if module boundaries add indirect function calls. Virtual functions, `std::function`, and dynamic `.so` plugins block compiler inlining and consume branch target buffer entries on every tick.

QuantCore v2.0 defines every hot-path boundary as a C++23 concept in `libs/qcore/core/include/qcore/`. `LiveTradingEngine` and `BacktestEngine` take their transport, gateway, queue model, and strategy as template parameters. With `-flto` link-time optimization, the compiler flattens the full tick-to-wire call chain into one inline instruction stream.

The trade-off is longer template compile times. QuantCore v2.0 limits that cost by moving cold-path code into static `.cpp` translation units. Session state machines, CLI parsers, hugepage setup, and logging backends compile once instead of per template instantiation.

## Why one core owns one shard

Cross-core queues are expensive in sub-microsecond paths. Passing a message across two pinned cores triggers cache-coherency traffic and adds roughly 130 ns per round trip.

QuantCore v2.0 follows the Single-Writer Principle. Each symbol shard runs on one isolated physical CPU core, such as Core 1. That thread owns packet receive, ITCH 5.0 decode, order book mutation, signal calculation, strategy execution, pre-trade risk checks, order state updates, ledger updates, and OUCH 5.0 encoding. Zero locks exist on that core.

All non-critical work moves off the hot core:

- Core 0 handles OS interrupts and runs the out-of-band Unix socket control daemon. That daemon updates live risk limits through a wait-free `SeqLock` and trips the kill switch through an atomic boolean flag.
- Core 2 drains per-thread single-producer single-consumer rings from the hot core. Core 2 formats Quill logs, aggregates `HdrHistogram` buckets, writes the append-only order journal, and runs feed watchdogs.
- Horizontal scaling partitions symbols by stock locate across multiple NIC receive queues. Each receive queue maps to its own isolated hot core with no shared mutable state between shards.

## Why the order book uses flat ladders and shared pools

In `hft-engine`, every active `OrderBook` allocates one 19.51 MiB `OrderBookMemory` block. That block holds two 262,144-slot hash arrays totaling 4.00 MiB and two 1,000,000-entry `PriceLevel*` tables totaling 15.26 MiB. Combined with the 263.21 MiB baseline order and level pools, 104 symbols commit 2,292.43 MiB. That footprint is 191.0 times larger than a 12 MiB L3 cache. Scaling to 500 symbols commits 10,019.07 MiB across 5,010 hugepages of 2 MiB each and triggers constant TLB and cache evictions.

QuantCore v2.0 replaces those sparse per-symbol structures with three compact layouts:

- `OrderBook` stores bids and asks in two contiguous sorted `FlatLadder` arrays of 16-byte `{price_ticks, PriceLevel*}` entries. The best price sits at `back()`. Bids sort in ascending order, and asks sort in descending order. Best-quote reads, inserts, and deletes at the top of the book run in O(1) at the array tail without shifting memory.
- `OrderBook` stores prices as signed 64-bit `int64_t` ticks with no fixed price window. The legacy book subtracted 500,000 ticks from the opening price using unsigned arithmetic. That subtraction underflowed for any stock under $50.00 and dropped quotes outside a $100 window. Signed 64-bit ticks cover the full ITCH 5.0 domain from $0.0001 to $200,000.0000 with no recentering.
- One shard-scoped `FlatOrderMap` and one shard-scoped `SlabPool` serve all symbols on a core. `FlatOrderMap` packs `{uint64_t key, OrderNode* value}` into 16-byte inline slots so four probe slots fit in one 64-byte cache line. It enforces a hard 70% load cap to prevent dynamic rehashing spikes and uses `UINT64_MAX` as the empty sentinel so order ID `0` remains valid.

Modeled steady-state memory for 500 symbols with 500,000 live orders and 100,000 active levels drops from 10,019.07 MiB to 56.27 MiB. That footprint fits in 29 hugepages of 2 MiB each.

## Why accounting uses exact 128-bit integer arithmetic

Floating-point weighted averages caused sign-inversion and unit-scaling bugs in `hft-engine`. `Position::update_on_fill` flipped sign on partial closes, and `PnLTracker` divided by `10000.0` while test inputs used dollar floats.

`PortfolioLedger` stores `net_qty` as `int64_t`, cost basis as `__int128` share-ticks, and realized PnL as `__int128` share-ticks inside a 64-byte `PositionRecord`. Every addition, partial close, full close, and sign-flipping reversal runs in exact integer math with zero rounding drift. When a symbol mid-price changes, `PortfolioLedger` updates portfolio unrealized PnL in O(1) by subtracting the cached symbol delta instead of allocating a temporary `std::vector` per tick.

## Why risk checks and order state run fail-closed

`hft-engine` declared a token-bucket rate limiter that never rejected orders, and it updated filled position counts on transmit enqueue instead of waiting for exchange execution reports.

QuantCore v2.0 separates pending exposure from confirmed inventory in `OrderManager`. Entering `PENDING_NEW` reserves pending buy or sell quantity before wire encoding. Only an outbound OUCH 5.0 type `E` execution message moves pending quantity into `PortfolioLedger`. A type `C` cancel message or type `J` reject message releases unexecuted exposure.

`PreTradeRiskGate` validates every order synchronously before wire encoding. It checks the kill switch, symbol halt state, maximum order size, 128-bit notional limit, projected worst-case position combining filled and pending quantity, best-quote fat-finger collar, self-trade prevention, and a fixed-point TSC token bucket that uses integer shifts instead of floating-point division. Any uncalibrated quote, halted symbol, stale feed, or breached daily stop-loss transitions the engine into `CANCEL_ONLY` or `KILL_SWITCH_TRIPPED` and emits cancel-all orders.

## Why backtesting uses dual-latency L3 queue models

Legacy `VirtualMatcher` ignored network latency and simplified queue priority. That gap produced optimistic backtest fills that did not hold in live trading.

`SimulatedExchange` in `libs/qcore/sim/` drives a deterministic single-threaded event loop with separate feed-arrival latency and order-entry latency. You choose one of three queue-position models at compile time:

- `L3FifoQueueModel` tracks exact market-by-order FIFO priority per price level. Quantity reductions keep priority, while quantity increases or price changes move the order to the queue tail.
- `RiskAdverseQueueModel` advances queue position strictly on trades and clamps depth drops to produce a conservative fill lower bound.
- `ProbQueueModel` attributes non-trade depth reductions between queue front and queue back using a power or logarithmic weighting curve. It subtracts cumulative trades to prevent double-counting.

## Architectural decisions and rejected alternatives

| ID | Decision | Adopted design | Rejected alternative | Reason |
| --- | --- | --- | --- | --- |
| ADR-01 | Repository layout | Modular `libqcore` CMake targets plus thin Layer 4 engines. | Monolithic executable (`hft-engine`). | Enforces identical strategy code across backtest and live runs, isolates Linux headers, and supports standalone fuzzing. |
| ADR-02 | Hot-path extension | C++23 concepts and template policies. | Virtual callbacks, `std::function`, or dynamic `.so` plugins. | Removes indirect call overhead and allows full cross-layer LTO inlining. |
| ADR-03 | Price ladder storage | Contiguous best-at-back `FlatLadder` arrays plus shared shard pools. | Sparse 15.26 MiB per-book pointer arrays or `std::map`. | Cuts 500-symbol memory by 178.1 times, removes unsigned price underflow, and keeps top-of-book updates in L1 cache. |
| ADR-04 | Order lookup index | Shard-shared fixed-capacity 16-byte AoS `FlatOrderMap` capped at 70% load. | Per-book 4 MiB SoA arrays, `std::unordered_map`, or dynamic `absl::flat_hash_map`. | Fits four slots per cache line and eliminates dynamic rehash latency spikes. |
| ADR-05 | Ledger arithmetic | `int64_t` price ticks with `__int128` cost basis and PnL. | Floating-point averages with `10000.0` rescaling. | Eliminates unit-scaling bugs, rounding drift, and per-tick heap allocation. |
| ADR-06 | Cross-thread queues | Padded `SPSCQueue` with cached indices plus wait-free `SeqLock`. | Mutex queues, `memory_order_seq_cst`, or unpadded rings. | Prevents false sharing across cores and avoids blocking the hot thread. |
| ADR-07 | Kernel-bypass transport | `PacketTransport` concept with Linux `AF_XDP` plus bundled eBPF redirect, and optional Solarflare `ef_vi`. | Hardcoded `AF_XDP` in `engine.hpp` without eBPF redirect. | Keeps Linux zero-copy runnable end to end while supporting Solarflare CTPIO as an optional build target. |
| ADR-08 | Observability | Quill per-thread SPSC deferred binary logging plus `HdrHistogram`. | Hot-path `std::cout` and fixed 100-microsecond direct-bucket histogram. | Keeps logging under 25 ns p50 and records full tails with Coordinated Omission correction. |
