# QuantCore architecture reference

This reference lists the endstate module dependency layers, C++23 concept contracts, cache-line layouts, wire protocol offsets, core assignments, and target SLO budgets for QuantCore. For the rationale behind these choices, read [the QuantCore architecture overview](architecture.md). For migration phases and cutover rules, read [migration.md](migration.md).

## Repository layout

The layout below is the endstate. Legacy `src/`, `market_feeder`, tests, and benchmarks remain in the repository until Phase 4 as described in [migration.md](migration.md).

```text
backtesting_engine/
├── design/
│   ├── architecture.md
│   ├── migration.md
│   ├── reference.md
│   ├── requirements.md
│   └── research/
│       ├── README.md
│       ├── legacy-audit.md
│       ├── reference-systems.md
│       ├── low-latency-rules.md
│       ├── algorithm-notes.md
│       └── verification-gates.md
├── examples/
│   └── simple_mm.hpp
├── libs/
│   └── qcore/
│       ├── include/qcore/
│       │   ├── types.hpp
│       │   ├── events.hpp
│       │   ├── concepts.hpp
│       │   ├── primitives/
│       │   ├── codecs/
│       │   ├── book/
│       │   ├── signals/
│       │   ├── accounting/
│       │   ├── oms_risk/
│       │   ├── telemetry/
│       │   ├── sim/
│       │   └── transport/
│       └── src/
│           ├── primitives/
│           ├── codecs/
│           ├── book/
│           ├── accounting/
│           ├── oms_risk/
│           ├── telemetry/
│           ├── sim/
│           └── transport/
├── apps/
│   ├── qengine-backtest/main.cpp
│   ├── qengine-live/main.cpp
│   └── qsim-exchange/main.cpp
├── tests/
│   ├── unit/
│   ├── integration/
│   ├── alloc_gate/
│   └── fixtures/
├── fuzz/
│   └── corpus/
├── benchmarks/
│   └── qcore/
├── cmake/
├── docs/
│   ├── archive/
│   └── specs/
├── CMakeLists.txt
└── CMakePresets.json
```

## Module dependency layers

Every CMake target in `libqcore` depends only on lower layers. No cyclic dependencies are permitted. The table is normative for module ownership and direct dependencies. The status column describes the repository at the time of writing.

| CMake target | Layer | Status | Artifact type | Direct dependencies | Supported platforms |
| --- | --- | --- | --- | --- | --- |
| `qcore::core` | Layer 0 | Scaffolded | Header-only domain types, events, and concepts | None | Linux, macOS, Windows |
| `qcore::primitives` | Layer 0 | Scaffolded | Header-only plus cold `.cpp` | `qcore::core` | Linux, macOS, Windows |
| `qcore::codecs` | Layer 1 | Scaffolded | Header-only decoders plus framing `.cpp` | `qcore::core`, `qcore::primitives` | Linux, macOS, Windows |
| `qcore::book` | Layer 2 | Scaffolded | Header-only hot path plus registry `.cpp` | `qcore::core`, `qcore::primitives` | Linux, macOS, Windows |
| `qcore::signals` | Layer 2 | Scaffolded | Header-only | `qcore::book` | Linux, macOS, Windows |
| `qcore::accounting` | Layer 2 | Scaffolded | Header-only hot path plus `.cpp` | `qcore::primitives`, `qcore::book` | Linux, macOS, Windows |
| `qcore::oms_risk` | Layer 2 | Scaffolded | Header-only risk gate plus OMS and ledger `.cpp` | `qcore::primitives`, `qcore::codecs`, `qcore::book`, `qcore::accounting` | Linux, macOS, Windows |
| `qcore::telemetry` | Cold path | Planned | Static library | `qcore::primitives`, `quill` | Linux, macOS, Windows |
| `qcore::sim` | Layer 3 | Scaffolded | Static library plus templated queue models | `qcore::book`, `qcore::accounting`, `qcore::oms_risk` | Linux, macOS, Windows |
| `qcore::transport_shm` | Layer 3 | Planned | Static library | `qcore::core`, `qcore::primitives` | Linux, macOS |
| `qcore::transport_tcp` | Layer 3 | Planned | Static library | `qcore::core`, `qcore::primitives` | Linux, macOS |
| `qcore::transport_afxdp` | Layer 3 | Planned | Optional static library plus `.bpf.c` | `qcore::primitives`, `libbpf`, `libxdp` | Linux x86_64 with `QCORE_WITH_AFXDP=ON` |
| `qcore::transport_efvi` | Layer 3 | Planned | Optional static library | `qcore::primitives`, `libciul` | Linux x86_64 with `QCORE_WITH_EFVI=ON` |
| `qengine-backtest` | Layer 4 | Planned | Executable | `qcore::sim`, `qcore::codecs`, `qcore::signals`, `qcore::telemetry` | Linux, macOS, Windows |
| `qengine-live` | Layer 4 | Planned | Executable | `qcore::oms_risk`, `qcore::signals`, `qcore::codecs`, `qcore::telemetry`, `qcore::transport_*` | Linux x86_64 |
| `qsim-exchange` | Layer 4 | Planned | Executable | `qcore::codecs`, `qcore::book`, `qcore::transport_shm`, `qcore::transport_tcp` | Linux, macOS |

`qcore::book` must not depend on `qcore::codecs`. Codecs translate wire bytes into domain events declared in `qcore::core`. The pipeline applies those events to the book.

`qcore::codecs` contains no socket code. `qcore::transport_tcp` owns non-blocking socket operations. The shard loop polls the driver and passes complete byte blocks to `SoupBinTcpSession`.

## C++23 concept contracts

All hot-path callbacks are `noexcept` and live in `libs/qcore/include/qcore/`.

```cpp
namespace qcore {

using PriceTicks = int64_t;
using Qty        = int32_t;
using Locate     = uint16_t;
using OrderId    = uint64_t;
using TsNs       = uint64_t;

enum class Side : uint8_t { Buy = 0, Sell = 1 };

template <typename C>
concept ClockConcept = requires(const C& c) {
	{ c.now_ns() } noexcept -> std::same_as<TsNs>;
};

template <typename G>
concept OrderGatewayConcept = requires(
	G& g, Locate loc, Side side, PriceTicks px, Qty qty, uint32_t ref) {
	{ g.send_new(ref, loc, side, px, qty) } noexcept -> std::same_as<bool>;
	{ g.send_replace(ref, uint32_t{}, px, qty) } noexcept -> std::same_as<bool>;
	{ g.send_cancel(ref, qty) } noexcept -> std::same_as<bool>;
};

template <typename B>
concept BookViewConcept = requires(const B& b, Side side, PriceTicks px) {
	{ b.best_bid() } noexcept -> std::same_as<PriceTicks>;
	{ b.best_ask() } noexcept -> std::same_as<PriceTicks>;
	{ b.qty_at_price(side, px) } noexcept -> std::same_as<Qty>;
};

template <typename S, typename BookT, typename GatewayT>
concept StrategyConcept = requires(
	S& s, Locate loc, const BookT& book, const OrderEvent& ev,
	const ExecReport& rep, GatewayT& gw, TsNs now) {
	{ s.on_book_update(loc, book, gw, now) } noexcept -> std::same_as<void>;
	{ s.on_trade(loc, ev, gw, now) } noexcept -> std::same_as<void>;
	{ s.on_exec_report(rep, gw, now) } noexcept -> std::same_as<void>;
	{ s.on_trading_state(loc, TradingState{}, gw, now) } noexcept -> std::same_as<void>;
};

template <typename T, typename Handler>
concept PacketTransportConcept = requires(
	T& transport, Handler&& handler, std::uint32_t max_batch) {
	{ transport.poll_rx(std::forward<Handler>(handler), max_batch) } noexcept
		-> std::same_as<std::uint32_t>;
};

}
```

`PacketTransportConcept` covers market-data receive. A transmit-capable transport may expose `send_frame(std::span<const std::byte>)` for test injection, but order entry uses the TCP session driver. `QueueModelConcept` is defined in the `qcore::sim` header with the operations used by `SimulatedExchange`; `L3FifoQueueModel`, `RiskAdverseQueueModel`, and `ProbQueueModel` implement it.

`TradingPipeline<Clock, Transport, Gateway, QueueModel, Strategy>` wraps the strategy's gateway reference in a gateway adapter. The adapter calls `PreTradeRiskGate`, then `OrderManager`, then the underlying `Gateway`. The strategy never sees the raw wire gateway.

## CPU core-pinning assignments

Hot cores run with `isolcpus`, `nohz_full`, `rcu_nocbs`, SMT disabled, and the `performance` CPU frequency governor.

| Physical core | Role and owned components | Synchronization boundary |
| --- | --- | --- |
| Core 0 | OS interrupts with `smp_affinity = 0x1`, socket setup, and the Unix socket control listener for `qengine-live`. | Writes `SeqLock<RiskLimits>`, atomic risk requests, and the atomic kill-switch request with release ordering. |
| Core 1 | Hot shard single writer: market-data transport, `Itch5Decoder`, `OrderBookShard`, `OfiSignalEngine`, `Strategy`, `PreTradeRiskGate`, `OrderManager`, `PortfolioLedger`, `Ouch5Codec`, `SoupBinTcpSession`, and TCP polling. | Zero locks. Polls the kill-switch flag and `SeqLock`, owns engine mode, and pushes journal and log records to outbound `SPSCQueue` rings with release ordering. |
| Core 2 | Cold backend: Quill formatter and disk sink, `HdrHistogram` aggregator, append-only OMS journal writer, and feed heartbeat watchdog. | Pops inbound `SPSCQueue` rings with acquire ordering and performs formatting and disk I/O. |
| Core 3 | Local simulation and replay feeder (`qsim-exchange`) over `SharedDmaTransport`. | Exchanges UMEM descriptors through `rx_ring`, `fill_ring`, and `tx_ring`. |

Additional shards use additional isolated cores, one per NIC receive queue. No hot shard writes another shard's book, order, or ledger state. Firm-wide aggregation runs on Core 2.

## State ownership and failure rules

The shard thread is the only writer for book, order, ledger, registry, and engine mode state. The control thread writes only requested limits and flags. The backend thread reads copies through SPSC rings and writes journal and log files.

| Condition | Required action |
| --- | --- |
| Telemetry ring full | Drop the record, increment a drop counter, continue trading. |
| Journal ring full | Set `AUDIT_BACKPRESSURE`, enter `CANCEL_ONLY`, emit cancel-all orders, and alert. |
| Feed watchdog timeout | Enter `CANCEL_ONLY` and emit cancel-all orders. |
| Sequence gap not recovered within watchdog interval | Enter `CANCEL_ONLY` and emit cancel-all orders. |
| Book invariant failure or capacity exhaustion | For capacity failure, enter `CANCEL_ONLY`. For an unresolvable invariant failure, enter `KILL_SWITCH_TRIPPED`. Emit cancel-all orders. |

Shard configuration sizes `FlatOrderMap` slots, order slots, level slots, and per-book ladder entries before the shard starts. The hot path does not resize these structures.

## Cache-line memory layouts

Every hot-path struct verifies size, alignment, and field offsets at compile time using `static_assert`.

| Structure | Size and alignment | Layout notes |
| --- | --- | --- |
| `OrderNode` | 64 bytes, `alignas(64)` | Intrusive doubly linked list links plus a `PriceLevel*` back-pointer for O(1) unlink on cancel or delete. |
| `PriceLevel` | 64 bytes, `alignas(64)` | Level price, aggregate quantity, order count, and FIFO head and tail pointers. |
| `PositionRecord` | 64 bytes, `alignas(64)` | Packs `int64_t net_qty`, `last_mark_ticks`, and three `__int128` accumulators: `cost_basis_ticks`, `realized_pnl_ticks`, and `cached_unrealized_ticks`. |
| `FlatOrderMap::Slot` | 16 bytes | Inline `{uint64_t key, OrderNode* value}` with `UINT64_MAX` as the empty sentinel. Four slots fit in one 64-byte cache line. |
| `SPSCQueue` header | 320 bytes, 5 cache lines | Places `write_idx_`, `read_idx_cache_`, `read_idx_`, and `write_idx_cache_` on separate 64-byte lines with `kPadding` buffer guards. |
| `JournalRecord` | 64 bytes | `seq` at 0 (8 B), `ts_ns` at 8 (8 B), `order_ref` at 16 (8 B), `user_ref` at 24 (8 B), `symbol` at 32 (8 B), `qty` at 40 (8 B), `price_ticks` at 48 (8 B), `type` at 56 (1 B), `flags` at 57 (1 B), `side` at 58 (1 B), padding at 59 (1 B), CRC32 at 60 (4 B). |

## Wire protocol specifications

All NASDAQ ITCH 5.0, MoldUDP64, SoupBinTCP 4.1, and OUCH 5.0 integer fields use unsigned big-endian encoding.

### MoldUDP64 and ITCH 5.0

A MoldUDP64 downstream header is 20 bytes: `Session` at offset 0 (10 bytes), `SequenceNumber` at offset 10 (8 bytes), and `MessageCount` at offset 18 (2 bytes). Each message block starts with a 2-byte big-endian length followed by an 11-byte ITCH 5.0 common header: `MessageType` at offset 0 (1 byte), `StockLocate` at offset 1 (2 bytes), `TrackingNumber` at offset 3 (2 bytes), and `Timestamp` at offset 5 (6 bytes).

| Type | Name | Length | Body fields and offsets | QuantCore action |
| --- | --- | --- | --- | --- |
| `S` | System Event | 12 B | `EventCode` at 11 (1 B) | Advance session phase state machine. |
| `R` | Stock Directory | 39 B | `Stock` at 11 (8 B), `MarketCat` at 19 (1 B), `FinStatus` at 20 (1 B), `RoundLot` at 21 (4 B), `Authenticity` at 29 (1 B), `LULDTier` at 32 (1 B) | Populate `InstrumentRegistry` and enable whitelisted books. |
| `H` | Stock Trading Action | 25 B | `Stock` at 11 (8 B), `TradingState` at 19 (1 B), `Reserved` at 20 (1 B), `Reason` at 21 (4 B) | Update instrument halt state, suspend quoting, and notify strategy. |
| `A` | Add Order, no MPID | 36 B | `OrderRef` at 11 (8 B), `Side` at 19 (1 B), `Shares` at 20 (4 B), `Stock` at 24 (8 B), `Price(4)` at 32 (4 B) | Allocate `OrderNode`, append to `PriceLevel`, insert into `FlatOrderMap`, and update OFI. |
| `F` | Add Order with MPID | 40 B | Same as `A` plus `Attribution` at 36 (4 B) | Same as `A` while storing MPID metadata. |
| `E` | Order Executed | 31 B | `OrderRef` at 11 (8 B), `ExecShares` at 19 (4 B), `MatchNum` at 23 (8 B) | Read resting price from `OrderNode`, deduct shares, increment volume, and emit `on_trade` at the resting price. |
| `C` | Order Executed With Price | 36 B | Same as `E` plus `Printable` at 31 (1 B) and `ExecPrice` at 32 (4 B) | Deduct shares, increment volume, and emit `on_trade` at `ExecPrice`. |
| `X` | Order Cancel | 23 B | `OrderRef` at 11 (8 B), `CancelledShares` at 19 (4 B) | Deduct shares from `OrderNode` and `PriceLevel`, delete at zero, and update OFI. |
| `D` | Order Delete | 19 B | `OrderRef` at 11 (8 B) | Unlink `OrderNode`, remove empty `PriceLevel`, erase from `FlatOrderMap`, free to pool, and update OFI. |
| `U` | Order Replace | 35 B | `OrigRef` at 11 (8 B), `NewRef` at 19 (8 B), `Shares` at 27 (4 B), `Price(4)` at 31 (4 B) | Inherit side, locate, and MPID from `OrigRef`, delete `OrigRef`, and append `NewRef` at the tail. |
| `P` | Trade, non-cross | 44 B | `OrderRef` at 11 (8 B), `Side` at 19 (1 B), `Shares` at 20 (4 B), `Stock` at 24 (8 B), `Price(4)` at 32 (4 B), `MatchNum` at 36 (8 B) | Emit `on_trade` without modifying the displayed book. |
| `Q` | Cross Trade | 40 B | `Shares` at 11 (8 B), `Stock` at 19 (8 B), `CrossPrice` at 27 (4 B), `MatchNum` at 31 (8 B), `CrossType` at 39 (1 B) | Emit the cross-trade callback without modifying the displayed book. |
| `B` | Broken Trade | 19 B | `MatchNumber` at 11 (8 B) | Emit a cold-path reconciliation alert. |

### SoupBinTCP 4.1 and OUCH 5.0

Each SoupBinTCP 4.1 packet starts with a 2-byte big-endian `PacketLength` containing payload length plus 1 and a 1-byte `PacketType`. Inbound OUCH 5.0 messages travel inside `U` Unsequenced Data packets. Outbound OUCH 5.0 messages travel inside `S` Sequenced Data packets. Both peers send heartbeats with `R` or `H` when 1 second passes without data.

| Direction | Type | Name | Base length | Wire fields and offsets |
| --- | --- | --- | --- | --- |
| In | `O` | Enter Order | 47 B plus TLV | `UserRefNum` at 1 (4 B), `Side` at 5 (1 B), `Qty` at 6 (4 B), `Symbol` at 10 (8 B), `Price` at 18 (8 B), `TIF` at 26 (1 B), `Display` at 27 (1 B), `Capacity` at 28 (1 B), `ISO` at 29 (1 B), `CrossType` at 30 (1 B), `ClOrdID` at 31 (14 B), `AppendageLen` at 45 (2 B). |
| In | `U` | Replace Order | 40 B plus TLV | Fixed header through `AppendageLen` at 38 (2 B) followed by variable TLV appendages. |
| In | `X` | Cancel Order | 9 B or 11 B plus TLV | `Type` at 0 (1 B), `UserRefNum` at 1 (4 B), `Qty` at 5 (4 B), optional `AppendageLen` at 9 (2 B). |
| Out | `A` | Order Accepted | 64 B plus TLV | `Ts` at 1 (8 B), `UserRefNum` at 9 (4 B), `Side` at 13 (1 B), `Qty` at 14 (4 B), `Symbol` at 18 (8 B), `Price` at 26 (8 B), `TIF` at 34 (1 B), `Display` at 35 (1 B), `OrderRefNum` at 36 (8 B), `Capacity` at 44 (1 B), `ISO` at 45 (1 B), `CrossType` at 46 (1 B), `OrderState` at 47 (1 B), `ClOrdID` at 48 (14 B), `AppendageLen` at 62 (2 B). |
| Out | `E` | Order Executed | 36 B plus TLV | `Ts` at 1 (8 B), `UserRefNum` at 9 (4 B), `Qty` at 13 (4 B), `Price` at 17 (8 B), `LiquidityFlag` at 25 (1 B), `MatchNum` at 26 (8 B), `AppendageLen` at 34 (2 B). |
| Out | `C` | Order Canceled | 20 B plus TLV | `Ts` at 1 (8 B), `UserRefNum` at 9 (4 B), `DecrementQty` at 13 (4 B), `Reason` at 17 (1 B), `AppendageLen` at 18 (2 B). |
| Out | `J` | Rejected Order | 31 B plus TLV | `Ts` at 1 (8 B), `UserRefNum` at 9 (4 B), `Reason` at 13 (2 B), `ClOrdID` at 15 (14 B), `AppendageLen` at 29 (2 B). |
| Out | `P` | Cancel Pending | 13 B or 15 B plus TLV | `Ts` at 1 (8 B), `UserRefNum` at 9 (4 B), optional `AppendageLen` at 13 (2 B). |
| Out | `U` | Order Replaced | Open item | Verified through offset 38: `Ts` at 1 (8 B), `OrigUserRefNum` at 9 (4 B), `UserRefNum` at 13 (4 B), `Side` at 17 (1 B), `Qty` at 18 (4 B), `Symbol` at 22 (8 B), `Price` at 30 (8 B), `TIF` at 38 (1 B). Trailing fields are OPI-01 in [requirements.md](requirements.md#open-protocol-items). |

## Target SLO budgets

These targets apply to Linux x86_64 on an isolated physical core with 3.5 GHz or higher invariant TSC, 2 MiB hugepages, SMT disabled, and GCC 14 or Clang 18 with `-O3 -march=native -flto`.

| Metric | Target budget | Verification method |
| --- | --- | --- |
| Core in-process latency, parse to signal, 104 symbols | p50 at most 80 ns, p99 at most 250 ns, p99.99 at most 1,500 ns | Calibrated `__rdtscp` into `HdrHistogram` on big-endian ITCH 5.0 replay. |
| Software tick-to-wire latency, receive to OUCH encode | p50 at most 250 ns, p99 at most 750 ns, p99.99 at most 3,000 ns | Active strategy, full `PreTradeRiskGate`, OMS transition, and 47-byte OUCH 5.0 encode. |
| Sustained single-core throughput | At least 5,000,000 valid ITCH 5.0 messages per second | 104 active books with zero receive-ring drops. |
| Hot-path heap allocations | 0 calls to `malloc`, `free`, `operator new`, or `operator delete` | Global interposer across 10,000,000 post-warmup messages with `QCORE_ENABLE_ALLOC_GATE=ON`. |
| Core domain memory residency | At most 32 MiB for 104 symbols and at most 64 MiB for 500 symbols | Fits within 32 2 MiB hugepages at steady state. |
| Deferred logging hot-path cost | p50 at most 25 ns, p99 at most 80 ns | Per-thread Quill SPSC ring with zero formatting on Core 1. |
| Kill-switch reaction time | At most 10 microseconds to halt new orders and 100 microseconds to enqueue cancel-all | Atomic flag poll on the next hot-loop iteration. |
| Hardware PMU efficiency | IPC at least 1.5, branch miss rate at most 1.5 percent, dTLB load misses at most 0.05 percent | `perf stat` on isolated Core 1 during 104-symbol replay. |
| Fuzz resilience | Zero crashes, out-of-bounds reads, or undefined-behavior reports | `libFuzzer` with ASAN and UBSAN across at least 10,000,000 inputs per codec. |
| Replay determinism | Identical order streams and `__int128` PnL across repeated runs | Two or more `qengine-backtest` runs on the same capture compared byte for byte. |
| Backtest and live parity | 100 percent order-decision parity | Same strategy and `TradingPipeline` against `qsim-exchange` with matched latency. |
