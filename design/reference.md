# QuantCore v2.0 architecture reference

This reference lists the module dependency layers, C++23 concept contracts, cache-line layouts, wire protocol offsets, core-pinning assignments, and target SLO budgets for QuantCore v2.0. For the rationale behind these choices, read [the QuantCore v2.0 architecture overview](architecture.md).

## Repository layout

Regenerate the top-level directory inventory on Windows PowerShell with `Get-ChildItem -Directory | Select-Object Name`.

```text
backtesting_engine/
	libs/qcore/
		core/include/qcore/
		primitives/{include/qcore/primitives, src}/
		codecs/{include/qcore/codecs, src}/
		book/{include/qcore/book, src}/
		signals/include/qcore/signals/
		accounting/{include/qcore/accounting, src}/
		oms_risk/{include/qcore/oms_risk, src}/
		telemetry/{include/qcore/telemetry, src}/
		sim/{include/qcore/sim, src}/
		transports/
			shm/{include/qcore/transport/shm, src}/
			afxdp/{include/qcore/transport/afxdp, src, bpf}/
			efvi/{include/qcore/transport/efvi, src}/
	apps/
		qengine-backtest/src/
		qengine-live/src/
		qsim-exchange/src/
	tests/
		unit/{primitives, codecs, book, signals, accounting, oms_risk, sim, telemetry}/
		integration/
		alloc_gate/
		fixtures/
	fuzz/corpus/
	benchmarks/qcore/
	cmake/
	design/
	docs/specs/
```

## Module dependency layers

Every CMake target in `libqcore` depends only on lower layers. No cyclic dependencies are permitted.

| CMake target | Layer | Artifact type | Direct dependencies | Supported platforms |
| --- | --- | --- | --- | --- |
| `qcore::core` | Layer 0 | Header-only | ISO C++23 STL | Linux, macOS, Windows |
| `qcore::primitives` | Layer 0 | Header-only plus cold `.cpp` | `qcore::core` | Linux, macOS, Windows |
| `qcore::codecs` | Layer 1 | Header-only decoders plus session `.cpp` | `qcore::primitives` | Linux, macOS, Windows |
| `qcore::book` | Layer 2 | Header-only hot path plus registry `.cpp` | `qcore::primitives`, `qcore::codecs` | Linux, macOS, Windows |
| `qcore::signals` | Layer 2 | Header-only | `qcore::book` | Linux, macOS, Windows |
| `qcore::accounting` | Layer 2 | Header-only hot path plus `.cpp` | `qcore::primitives`, `qcore::book` | Linux, macOS, Windows |
| `qcore::oms_risk` | Layer 2 | Header-only risk gate plus OMS `.cpp` | `qcore::primitives`, `qcore::codecs`, `qcore::book`, `qcore::accounting` | Linux, macOS, Windows |
| `qcore::telemetry` | Cold path | Static library | `qcore::primitives`, `quill` | Linux, macOS, Windows |
| `qcore::sim` | Layer 3 | Static library plus templated queue models | `qcore::book`, `qcore::oms_risk` | Linux, macOS, Windows |
| `qcore::transport_shm` | Layer 3 | Static library | `qcore::primitives` | Linux, macOS |
| `qcore::transport_afxdp` | Layer 3 | Optional static library plus `.bpf.c` | `qcore::primitives`, `libbpf`, `libxdp` | Linux x86_64 (`-DQCORE_WITH_AFXDP=ON`) |
| `qcore::transport_efvi` | Layer 3 | Optional static library | `qcore::primitives`, `libciul` | Linux x86_64 (`-DQCORE_WITH_EFVI=ON`) |
| `qengine-backtest` | Layer 4 | Executable | `qcore::sim`, `qcore::signals`, `qcore::telemetry` | Linux, macOS, Windows |
| `qengine-live` | Layer 4 | Executable | `qcore::oms_risk`, `qcore::signals`, `qcore::telemetry`, selected `transport_*` | Linux x86_64 |
| `qsim-exchange` | Layer 4 | Executable | `qcore::codecs`, `qcore::book`, `qcore::transport_shm` | Linux, macOS |

## C++23 concept contracts

All hot-path callbacks are `noexcept` and live in `libs/qcore/core/include/qcore/`.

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

template <typename S, typename BookT, typename GatewayT>
concept StrategyConcept = requires(
	S& s, Locate loc, const BookT& book, const OrderEvent& ev,
	const ExecReport& rep, GatewayT& gw, TsNs now) {
	{ s.on_book_update(loc, book, gw, now) } noexcept -> std::same_as<void>;
	{ s.on_trade(loc, ev, gw, now) } noexcept -> std::same_as<void>;
	{ s.on_exec_report(rep, gw, now) } noexcept -> std::same_as<void>;
	{ s.on_trading_state(loc, TradingState{}, gw, now) } noexcept -> std::same_as<void>;
};

}
```

## CPU core-pinning assignments

Hot cores run with `isolcpus`, `nohz_full`, `rcu_nocbs`, SMT disabled, and the `performance` CPU frequency governor.

| Physical core | Role and owned components | Synchronization boundary |
| --- | --- | --- |
| Core 0 | OS interrupts (`smp_affinity = 0x1`) and out-of-band Unix socket control daemon. | Writes `SeqLock<RiskLimits>` and atomic `kill_switch_` with release ordering. |
| Core 1 | Hot shard single writer: transport receive and transmit, `Itch5Decoder`, `OrderBookShard`, `OfiSignalEngine`, strategy, `PreTradeRiskGate`, `OrderManager`, `PortfolioLedger`, and `Ouch5Codec`. | Zero locks. Polls `kill_switch_`, reads `SeqLock`, and pushes binary events to outbound `SPSCQueue` rings with release ordering. |
| Core 2 | Cold backend: Quill formatter and disk sink, `HdrHistogram` aggregator, append-only OMS journal, and feed heartbeat watchdog. | Pops inbound `SPSCQueue` rings with acquire ordering and performs all formatting and disk I/O. |
| Core 3 | Local test and simulation feeder (`qsim-exchange`) over `SharedDmaTransport` v2. | Exchanges UMEM descriptors via `rx_ring`, `fill_ring`, and `tx_ring`. |

## Cache-line memory layouts

Every hot-path struct verifies size, alignment, and field offsets at compile time using `static_assert`.

| Structure | Size and alignment | Layout notes |
| --- | --- | --- |
| `OrderNode` | 64 bytes, `alignas(64)` | Intrusive doubly linked list links plus a `PriceLevel*` back-pointer for O(1) unlink on cancel or delete. |
| `PriceLevel` | 64 bytes, `alignas(64)` | Holds level price, aggregate quantity, order count, and FIFO head and tail pointers without split cache-line loads. |
| `PositionRecord` | 64 bytes, `alignas(64)` | Packs `int64_t net_qty`, `last_mark_ticks`, and three `__int128` accumulators (`cost_basis_ticks`, `realized_pnl_ticks`, `cached_unrealized_ticks`). |
| `FlatOrderMap::Slot` | 16 bytes | Inline `{uint64_t key, OrderNode* value}` with `UINT64_MAX` as the empty sentinel. Four slots fit in one 64-byte cache line. |
| `SPSCQueue` header | 320 bytes (5 cache lines) | Places `write_idx_`, `read_idx_cache_`, `read_idx_`, and `write_idx_cache_` on separate 64-byte lines with `kPadding` buffer guards. |

## Wire protocol specifications

All NASDAQ ITCH 5.0, MoldUDP64, SoupBinTCP 4.1, and OUCH 5.0 integer fields use unsigned big-endian encoding.

### MoldUDP64 and ITCH 5.0

A MoldUDP64 downstream header is 20 bytes: `Session` (10 bytes at offset 0), `SequenceNumber` (8 bytes at offset 10), and `MessageCount` (2 bytes at offset 18). Each message block starts with a 2-byte big-endian length followed by an 11-byte ITCH 5.0 common header: `MessageType` (1 byte at offset 0), `StockLocate` (2 bytes at offset 1), `TrackingNumber` (2 bytes at offset 3), and `Timestamp` (6 bytes at offset 5).

| Type | Name | Length | Body fields and offsets | QuantCore v2.0 action |
| --- | --- | --- | --- | --- |
| `S` | System Event | 12 B | `EventCode` (1 B at 11) | Advance session phase state machine. |
| `R` | Stock Directory | 39 B | `Stock` (8 B at 11), `MarketCat` (1 B at 19), `FinStatus` (1 B at 20), `RoundLot` (4 B at 21), `Authenticity` (1 B at 29), `LULDTier` (1 B at 32) | Populate `InstrumentRegistry` and enable whitelisted books. |
| `H` | Stock Trading Action | Verify full Nasdaq PDF | `Stock`, `TradingState` (`H`, `P`, `Q`, or `T`), `Reserved`, `Reason` | Update instrument halt state, suspend quoting, and notify strategy. |
| `A` | Add Order (No MPID) | 36 B | `OrderRef` (8 B at 11), `Side` (1 B at 19), `Shares` (4 B at 20), `Stock` (8 B at 24), `Price(4)` (4 B at 32) | Allocate `OrderNode`, append to `PriceLevel`, insert into `FlatOrderMap`, and update OFI. |
| `F` | Add Order (MPID) | 40 B | Same as `A` plus `Attribution` (4 B at 36) | Same as `A` while storing MPID metadata. |
| `E` | Order Executed | 31 B | `OrderRef` (8 B at 11), `ExecShares` (4 B at 19), `MatchNum` (8 B at 23) | Read resting price from `OrderNode`, deduct shares, increment volume, and emit `on_trade` at resting price. |
| `C` | Order Executed With Price | 36 B | Same as `E` plus `Printable` (1 B at 31), `ExecPrice(4)` (4 B at 32) | Deduct shares, increment volume, and emit `on_trade` at `ExecPrice`. |
| `X` | Order Cancel | 23 B | `OrderRef` (8 B at 11), `CancelledShares` (4 B at 19) | Deduct shares from `OrderNode` and `PriceLevel`, delete if zero, and update OFI. |
| `D` | Order Delete | 19 B | `OrderRef` (8 B at 11) | Unlink `OrderNode`, remove empty `PriceLevel`, erase from `FlatOrderMap`, free to pool, and update OFI. |
| `U` | Order Replace | 35 B | `OrigRef` (8 B at 11), `NewRef` (8 B at 19), `Shares` (4 B at 27), `Price(4)` (4 B at 31) | Inherit side, locate, and MPID from `OrigRef`, delete `OrigRef`, and append `NewRef` at tail. |
| `P` | Trade (Non-Cross) | 44 B | `OrderRef` (8 B at 11), `Side` (1 B at 19), `Shares` (4 B at 20), `Stock` (8 B at 24), `Price(4)` (4 B at 32), `MatchNum` (8 B at 36) | Fire `on_trade` without modifying the displayed book. |
| `Q` | Cross Trade | 40 B | `Shares` (8 B at 11), `Stock` (8 B at 19), `CrossPrice(4)` (4 B at 27), `MatchNum` (8 B at 31), `CrossType` (1 B at 39) | Fire cross-trade callback without modifying the displayed book. |
| `B` | Broken Trade | 19 B | 11 B header plus 8 B `MatchNumber` (verify offset 11 against Nasdaq PDF) | Emit cold-path reconciliation alert. |

### SoupBinTCP 4.1 and OUCH 5.0

Each SoupBinTCP 4.1 packet starts with a 2-byte big-endian `PacketLength` (payload length plus 1) and a 1-byte `PacketType`. Inbound OUCH 5.0 messages travel inside `U` (Unsequenced Data) packets. Outbound OUCH 5.0 messages travel inside `S` (Sequenced Data) packets. Both peers send heartbeats (`R` or `H`) when 1 second passes with no data.

| Direction | Type | Name | Base length | Key wire fields and offsets |
| --- | --- | --- | --- | --- |
| In | `O` | Enter Order | 47 B plus TLV | `UserRefNum` (4 B at 1), `Side` (1 B at 5), `Qty` (4 B at 6), `Symbol` (8 B at 10), `Price` (8 B at 18), `TIF` (1 B at 26), `Display` (1 B at 27), `Capacity` (1 B at 28), `ISO` (1 B at 29), `CrossType` (1 B at 30), `ClOrdID` (14 B at 31), `AppendageLen` (2 B at 45). |
| In | `U` | Replace Order | 40 B plus TLV | Fixed header through `AppendageLen` (2 B at 38) followed by variable TLV appendages. |
| In | `X` | Cancel Order | 9 B (11 B plus TLV) | `Type` (1 B at 0), `UserRefNum` (4 B at 1), `Qty` (4 B at 5), optional `AppendageLen` (2 B at 9). |
| Out | `A` | Order Accepted | 64 B plus TLV | `Ts` (8 B at 1), `UserRefNum` (4 B at 9), `Side` (1 B at 13), `Qty` (4 B at 14), `Symbol` (8 B at 18), `Price` (8 B at 26), `TIF` (1 B at 34), `Display` (1 B at 35), `OrderRefNum` (8 B at 36), `Capacity` (1 B at 44), `ISO` (1 B at 45), `CrossType` (1 B at 46), `OrderState` (1 B at 47), `ClOrdID` (14 B at 48), `AppendageLen` (2 B at 62). |
| Out | `E` | Order Executed | 36 B plus TLV | `Ts` (8 B at 1), `UserRefNum` (4 B at 9), `Qty` (4 B at 13), `Price` (8 B at 17), `LiquidityFlag` (1 B at 25), `MatchNum` (8 B at 26), `AppendageLen` (2 B at 34). |
| Out | `C` | Order Canceled | 20 B plus TLV | `Ts` (8 B at 1), `UserRefNum` (4 B at 9), `DecrementQty` (4 B at 13), `Reason` (1 B at 17), `AppendageLen` (2 B at 18). |
| Out | `J` | Rejected Order | 31 B plus TLV | `Ts` (8 B at 1), `UserRefNum` (4 B at 9), `Reason` (2 B at 13), `ClOrdID` (14 B at 15), `AppendageLen` (2 B at 29). |
| Out | `P` | Cancel Pending | 13 B (15 B plus TLV) | `Ts` (8 B at 1), `UserRefNum` (4 B at 9), optional `AppendageLen` (2 B at 13). |
| Out | `U` | Order Replaced | Verify full Nasdaq PDF | Verified through offset 38: `Ts` (8 B at 1), `OrigUserRefNum` (4 B at 9), `UserRefNum` (4 B at 13), `Side` (1 B at 17), `Qty` (4 B at 18), `Symbol` (8 B at 22), `Price` (8 B at 30), `TIF` (1 B at 38). |

## Target SLO budgets

These targets apply to Linux x86_64 on an isolated physical core (3.5 GHz or higher invariant TSC, 2 MiB hugepages, SMT disabled, GCC 14 or Clang 18 with `-O3 -march=native -flto`).

| Metric | Target budget | Verification method |
| --- | --- | --- |
| Core in-process latency (parse to signal, 104 symbols) | p50 <= 80 ns, p99 <= 250 ns, p99.99 <= 1,500 ns | Calibrated `__rdtscp` into `HdrHistogram` on big-endian ITCH 5.0 replay. |
| Software tick-to-wire latency (receive to OUCH encode) | p50 <= 250 ns, p99 <= 750 ns, p99.99 <= 3,000 ns | Active strategy, full `PreTradeRiskGate`, OMS transition, and 47-byte OUCH 5.0 encode. |
| Sustained single-core throughput | >= 5,000,000 valid ITCH 5.0 messages per second | 104 active books with zero receive-ring drops. |
| Hot-path heap allocations | 0 calls to `malloc`, `free`, `operator new`, or `operator delete` | Global interposer across 10,000,000 post-warmup messages (`-DQCORE_ENABLE_ALLOC_GATE=ON`). |
| Core domain memory residency | <= 32 MiB (104 symbols), <= 64 MiB (500 symbols) | Fits within 32 2 MiB hugepages at steady state. |
| Deferred logging hot-path cost | p50 <= 25 ns, p99 <= 80 ns | Per-thread Quill SPSC ring with zero formatting on Core 1. |
| Kill-switch reaction time | <= 10 microseconds to halt new orders, <= 100 microseconds to enqueue cancel-all | Atomic flag poll on next hot-loop iteration. |
| Hardware PMU efficiency | IPC >= 1.5, branch miss rate <= 1.5%, dTLB load misses <= 0.05% | `perf stat` on isolated Core 1 during 104-symbol replay. |
| Fuzz resilience | 0 crashes, 0 out-of-bounds reads, 0 undefined-behavior reports | `libFuzzer` with ASAN and UBSAN across >= 10,000,000 inputs per codec. |
