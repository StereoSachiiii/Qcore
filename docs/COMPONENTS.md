# Component Reference

> Legacy `hft-engine` documentation. QuantCore design lives in [design/reference.md](../design/reference.md). This document applies until the legacy engine is removed in Phase 4.

This document is a directory- and module-level reference for every source file in the
repository. It describes what each component owns, its key API surface, and how the
pieces fit together. For the runtime call sequence and design trade-offs see
[ARCHITECTURE.md](ARCHITECTURE.md); for build commands and CLI flags see
[BUILD_AND_RUN.md](BUILD_AND_RUN.md).

## 1. Repository Layout

```text
backtesting_engine/
├─ CMakeLists.txt              Build definition, compiler/linker flags, target list
├─ CMakePresets.json           Ninja presets for Linux (clang++) and Windows (MSVC)
├─ README.md                   Concise project entry point
├─ BENCHMARK_LOGS.md           Historical benchmark logs and analysis
├─ docs/                       This documentation set
├─ scripts/
│  ├─ build_and_tune.sh        Apply tuning, configure Release+PGO_USE, build all
│  ├─ build_and_run.sh         Build + run benchmarks / SHM feeder / AF_XDP engine
│  ├─ tune_low_latency.sh      Host/NIC tuning helper (requires root for most actions)
│  └─ setup_veth.sh            Create veth pair for network experiments
├─ scratch/                    Ad-hoc ITCH inspection helpers, not in CMake:
│  ├─ inspect_itch.py          Prints the first 64 bytes of a sample ITCH file as hex
│  └─ itch_analyzer.cpp        Counts ITCH message types in a length-prefixed file
├─ src/
│  ├─ main.cpp                 `hft_engine` executable
│  ├─ feeder/market_feeder.cpp `market_feeder` executable
│  └─ core/                    Header-only engine, data structures, strategy, network
├─ tests/                      Standalone test programs (4 registered in CMake)
└─ benchmarks/                 Standalone microbenchmarks (6 registered in CMake) + notes
```

`src/core/` is header-only: every file is `.hpp`, and the only compiled translation
units in the project are the two executables, the registered tests, and the registered
benchmarks. CMake exposes `hft_core` as an `INTERFACE` library whose include directories
are `src/` and `src/core/`, and adds POSIX/pthread/libbpf/libxdp link dependencies on
Unix.

## 2. Core Types and Configuration

| File | Contents | Notes |
| :--- | :--- | :--- |
| `src/core/config.hpp` | `namespace config`: `MAX_ORDERS = 4'000'000`, `MAX_PRICE_LEVELS = 500'000`, `PRICE_WINDOW = 1'000'000`, `INDEX_SIZE = 1 << 18` (262,144 slots), `INDEX_MASK`, `OFI_ALPHA = 0.05`, `ZSCORE_ALPHA = 0.001`. | Global sizing and signal constants. There are currently no `static_assert`s tying down relationships between these values (an item in the repository's issue notes). |
| `src/core/types/order.hpp` | `struct alignas(16) Order`. Fields: `next`/`prev` (intrusive level queue pointers), `order_ref`, `price`, `shares`, `stock_locate`, `side`, `msg_type`, `timestamp_ns`, and an 8-byte union for `new_order_ref` (`U`), `symbol[8]` (`R`), or `printable` + `market_category` (`C`/`R`), plus `pad_[8]`. | Currently 64 bytes (`static_assert` permits 56 or 64). One reused instance (`current_order_`) lives in `HFTEngine` and is passed to the strategy and manager without copying. |
| `src/core/types/price_level.hpp` | `PriceLevel`: `price`, `total_qty`, `head`, `tail`, `order_count`. | 40 bytes with alignment. Represents one price point's FIFO queue; allocated from `level_pool_` on first order at a price. |
| `src/core/types/orderbook_memory.hpp` | `struct alignas(4096) OrderBookMemory`: `uint64_t keys[262144]`, `Order* orders[262144]`, `char _pad0[4096]`, `PriceLevel* price_levels[2][1'000'000]`, `char _pad1[4096]`, `HierarchicalBitset bits[2]`. | Single 4096-aligned allocation per order book, ~19.5 MiB (`sizeof` = 20,459,520 bytes). The `_pad` arrays are alignment padding, not `mprotect`ed guard pages. |
| `src/core/types/strategy_types.hpp` | `Position` (`update_on_fill`), `PnLSummary`, `VirtualOrder` (`price`, `qty`, `volume_ahead`, `active`), `StockOrders` (`bid`, `ask`). | `Position::update_on_fill` has the partial-close bug exercised by the failing `strategy_test` (see [BENCHMARKS_AND_TESTS.md](BENCHMARKS_AND_TESTS.md)). |
| `src/core/types/order_book_event.hpp` | `struct alignas(64) OrderBookEvent` (64 bytes). | Included by `orderbook.hpp` but not currently produced or consumed anywhere in the hot path. Appears to be a planned/alternate event representation. |

### Utilities

| File | Contents | Notes |
| :--- | :--- | :--- |
| `src/core/utils/compiler.hpp` | `FORCE_INLINE`, `FAST_SQRT`, `alloc_zeroed_aligned(size)`, `free_zeroed_aligned(ptr, size)`. | Linux: `mmap(MAP_PRIVATE|MAP_ANONYMOUS|MAP_POPULATE)` + `madvise(MADV_HUGEPAGE)`, freed with `munmap`. Windows: `VirtualAlloc` zeroed memory / `VirtualFree`. Other: aligned allocation. Used for `OrderBook` and `OrderBookMemory`. `FAST_SQRT` maps to `__builtin_sqrt`/`sqrt`. |
| `src/core/utils/hash.hpp` | `hash_util::murmur64(uint64_t)`. | Implements the SplitMix64 finalizer (`x ^= x>>30; x *= 0xbf58...; ...`), despite the `murmur64` name. Used for the order-reference hash index and prefetch. |
| `src/core/utils/taggedPtr.hpp` | `TaggedPtr { void* ptr; uint64_t tag; }` with equality operators. | Tagged pointer used by `ObjectPool`'s atomic free-list head to avoid ABA. |
| `src/core/timer.hpp` | `Timer`: `start()`, `elapsed_ns()`, `elapsed_us()`, `elapsed_ms()` using `std::chrono::steady_clock`. | Used by `benchmarks/queue_benchmark.cpp` and `tests/timer_test.cpp`. |

## 3. Data Structures and Primitives

| File | Key types / API | Role and notes |
| :--- | :--- | :--- |
| `src/core/hierarchical_bitset.hpp` | `struct HierarchicalBitset`: 4 levels (`L0_WORDS=15,625`, `L1_WORDS=245`, `L2_WORDS=4`, `l3`), `set`, `reset`, `is_empty`, `find_first`, `find_last`, `find_next`, `find_prev`. | Fixed 1,000,000-bit bitmap with summary levels for O(1)-ish first/last set bit discovery. `memset` in constructor initializes all levels to zero. |
| `src/core/object_pool.hpp` | `ObjectPool<T, MaxObjects>` (lock-free), `SingleThreadedObjectPool<T, MaxObjects>`. | Preallocates all slots at construction with 64-byte alignment. Free-list `next` pointers are stored inside the slots, so both require `sizeof(T) >= sizeof(void*)` (and pointer alignment for the lock-free pool). `ObjectPool` uses a `TaggedPtr` CAS loop and calls placement `new`/destructors; the single-threaded version is non-atomic and non-copyable. |
| `src/core/queue.hpp` | `SPSCQueue<T, Capacity>`: `try_push`, `try_pop`, `try_push_batch`, `try_pop_batch`. `SPMCQueue<T, Capacity>`: `try_push`, `try_pop` with CAS. | Both require power-of-two capacity. `SPSCQueue` reserves one slot (capacity N holds N−1). `SPMCQueue` advertises single-producer/multiple-consumer; producers check a shared `_free_idx` and consumers CAS `_head`. Neither uses `alignas(64)` on the `_buffer` array itself, only on indices. |

## 4. ITCH Parsing

| File | Contents | Notes |
| :--- | :--- | :--- |
| `src/core/data/itch_file_parser.hpp` | Free helpers `read_be16`, `read_be32`, `read_be64`, `read_be48`; per-message `parse_add_order`, `parse_add_order_mpid`, `parse_order_executed`, `parse_order_executed_with_price`, `parse_order_cancel`, `parse_delete_order`, `parse_order_replace`, `parse_stock_directory`; `class ITCHParser` with static `interest_mask_[65536]`, `init()`, `set_interest()`, `clear_interest()`, `parse(const uint8_t*, Order&)`. | Active parser. `parse()` reads byte 0 for the message type, ignores `T`, checks the locate interest mask for everything except `S`/`R`/`H`, then dispatches to the per-type helper. No length/bounds checks. `S`, `P`, `Q`, `B` are parsed inline; `E` does not set `price`; `B` passes the interest check and is returned as parsed. `interest_mask_` is process-global static state. |
| `src/core/data/legacy_parser.hpp` | Earlier standalone `class ITCHParser` with `parse_add_order`/`parse_delete_order` using manual byte loops, writing `order.stock` and dividing price by 10000. | Not included anywhere in the current build. Has no include guard; appears to be a historical/obsolete parser kept in the tree. Do not use as a reference for the active `Order` layout. |

The message → book-action mapping, and the quirks (`C` treated as cancel,
`E` missing price, `B` not processable/dispatched), are detailed in
[ARCHITECTURE.md §4–5](ARCHITECTURE.md#4-itch-parsing).

## 5. Order Book and Engine

| File | Key types / API | Role and notes |
| :--- | :--- | :--- |
| `src/core/orderbook.hpp` | `class OrderBook` (non-copyable/non-movable): constructor takes shared `SingleThreadedObjectPool<Order, MAX_ORDERS>&` and `SingleThreadedObjectPool<PriceLevel, MAX_PRICE_LEVELS>&`; methods `apply_add`, `apply_delete`, `apply_cancel`, `apply_execute`, `apply_replace`, `get_order`, `best_bid`, `best_ask`, `bid_qty`, `ask_qty`, `qty_at_price`, `weighted_mid`, `mid_price`, `update_ofi`, `get_ofi`, `get_ofi_zscore`, `get_ofi_raw`, `get_normalized_ofi`, `get_imbalance`, `get_book_imbalance`, `get_total_volume`, `get_last_update_ns`, `get_drops`, `prefetch_order_bucket`, `set_market_category`. | Owns one `OrderBookMemory` allocated in its constructor; all price/order state lives there or in the referenced pools. Fixed price window established by the first add when the book has no orders. Hash index helpers are private (`index_insert_impl`, `index_find_impl`, `index_erase_impl`) and use the SoA `keys`/`orders` arrays. OFI is recomputed lazily only when top-of-book changes. |
| `src/core/order_book_manager.hpp` | `class OrderBookManager`: `add_to_whitelist`, `process_order`, `get_or_create_book`, `get_order`, `get_book` (const/non-const), `get_message_count`, destructor that destroys and frees all created books. | Owns `books_[65536]`, shared `order_pool_` and `level_pool_`, whitelist `unordered_set`, and static 256-entry `dispatch_` table. `R` messages are handled ahead of dispatch (whitelist check, interest bit, lazy book creation) and always return `nullptr`. Non-`R` messages only create a book when the whitelist is empty; if a book is missing and whitelist is non-empty, returns `nullptr`. `S/P/Q` map to `dispatch_noop`. |
| `src/core/engine.hpp` | `template<typename StrategyType> class HFTEngine`: `process_message(const uint8_t*, uint32_t len)`, `run_shared_dma(shm_name)`, `run_af_xdp_live(ifname, queue_id, force_zero_copy)`, `run(target, queue_id, force_zero_copy)`, `get_manager()`. | Owns `OrderBookManager manager_`, a reused `Order current_order_`, and a raw pointer to the strategy. On construction calls `ITCHParser::init()` (all locates interested). `process_message` optionally strips Ethernet/IPv4/UDP headers, parses, calls `strategy_->on_event`, applies the book update, then calls `on_order_book_update` and (for `P`/`E`) `on_trade`. Shared-DMA loop batches 8 descriptors and prefetches the next frame + order bucket; AF_XDP loop polls up to 64 frames. `run()` treats targets `"shm"`, `"--shm"`, or starting with `/` as shared-memory names, everything else as an AF_XDP interface. |

## 6. Ingestion, Network, and Execution Building Blocks

All network code lives under `src/core/network/`; execution and risk are under
`src/core/execution/` and `src/core/risk/`.

| File | Key types / API | Role and notes |
| :--- | :--- | :--- |
| `src/core/network/xdp_umem.hpp` | Constants `UMEM_FRAME_SIZE=4096`, `UMEM_NUM_FRAMES=8192`, `UMEM_TOTAL_SIZE=32 MiB`; `PacketDescriptor alignas(64)`; `PacketRingBuffer alignas(64)` with `enqueue`, `dequeue`, `dequeue_batch`, `peek`, `available`; `XdpUmem` with `init(total_size, use_hugepages)`, `get_frame`, `base_address`, `size`, destructor. | Single-producer/single-consumer descriptor ring (capacity 8,192, one slot reserved → 8,191 usable). `XdpUmem` allocates zeroed memory via `HugepageMemory` and frees in its destructor. `PacketRingBuffer` has `producer_head_` and `consumer_tail_` on separate cache lines. |
| `src/core/network/hugepage_memory.hpp` | `enum class HugepageSize { DEFAULT_2MB, PAGE_1GB, STANDARD_4KB }`; `HugepageMemory::allocate(size, page_size)` / `deallocate(ptr, size, page_size)`. | Platform-specific allocation: Linux `mmap` with `MAP_HUGETLB` (2 MiB / 1 GiB) falling back to normal `mmap`, then `mlock`; Windows tries `SeLockMemoryPrivilege` and `VirtualAlloc(MEM_LARGE_PAGES)` with fallback and `VirtualLock`; other platforms `posix_memalign`. Sizes rounded up to page size. Does not report whether the hugepage request actually succeeded. |
| `src/core/network/shared_dma_channel.hpp` | `DEFAULT_SHM_NAME = "/hft_nic_dma_channel"`; `pin_thread_to_cpu(int)` helper; `struct alignas(64) SharedDmaLayout`; `class SharedDmaChannel` with `open(name, create)`, `close_channel`, `unlink_channel`, `layout()`, `rx_ring()`, `tx_ring()`, `fill_ring()`, `get_frame(addr)`. | POSIX shared-memory transport for the feeder↔engine channel. Layout contains `rx_ring`, `tx_ring`, `fill_ring`, `engine_ready`, `feeder_ready`, `should_stop`, `total_rx_packets`, `total_tx_packets`, and the 32 MiB `umem_frames` array. Creating opens with `shm_unlink` then `shm_open(O_CREAT|O_RDWR)`, `ftruncate`, `mmap`, `mlock`, placement-news the layout, and attempts to fill `fill_ring`. Includes POSIX headers unconditionally (Linux/macOS only). |
| `src/core/network/af_xdp_socket.hpp` | `XSK_RING_NUM_DESCS=4096`, `XSK_FRAME_SIZE=4096`, `XSK_UMEM_SIZE=16 MiB`; `class LinuxAfXdpSocket` with `init(ifname, queue_id, force_zero_copy, use_hugepages)`, `poll_rx(handler, batch_size)`, `is_zero_copy()`, `cleanup()`. | Linux implementation includes `<bpf/bpf.h>` and xdp/xsk.h from libbpf/libxdp; creates an XSK UMEM of 4,096 frames and RX/TX/fill/completion rings, attempts zero-copy DRV mode then falls back to SKB copy mode, prepopulates fill ring, polls RX descriptors and invokes handler in place. Non-Linux stub returns true from `init()` and 0 from `poll_rx()`. No TX submission path in the engine uses this class. |
| `src/core/network/zero_copy_receiver.hpp` | `class ZeroCopyMarketDataReceiver`: `init(use_hugepages)`, `umem()`, `rx_ring()`, `fill_ring()`, `poll_and_dispatch(handler, max_batch)`. | Software-side receiver model for benchmarks/tests: 32 MiB UMEM + RX/fill rings; prepopulates fill ring (last enqueue overflows the reserved-slot ring), dequeues up to `max_batch`, prefetches frame, invokes handler on the UMEM pointer, returns frame to fill ring. No kernel/XDP involvement. |
| `src/core/network/zero_copy_transmitter.hpp` | `class alignas(64) ZeroCopyOrderTransmitter`: `init(firm_id, symbol, use_hugepages)`, `set_risk_limits`, `send_order(side, shares, price, bbo_ref_price)`, `tx_ring()`, `risk_checker()`. | Owns 32 MiB TX UMEM, TX ring, unused completion ring, `FastRiskChecker`, and `OuchOrderTemplate`. `send_order` runs risk, takes next UMEM frame round-robin, formats the OUCH message, enqueues TX descriptor, and (on enqueue success) calls `risk_checker_.on_fill(...)`. Used by `full_tick_to_wire_benchmark`; not wired to the engine or a NIC. |
| `src/core/execution/ouch_order_template.hpp` | `struct OuchEnterOrderMsg` (packed, 39 bytes) and `class alignas(64) OuchOrderTemplate` with `init(firm, symbol, capacity)` and `format_order(destination, side, shares, price)`. | Pre-baked static OUCH 5.0 Enter Order template; `format_order` memcpys 39 bytes and patches token (incrementing), side, shares, price. Defaults: `type='O'`, TIF 0, display `'Y'`, sweep `'N'`, min qty 0, cross `'N'`, customer `'N'`. Host byte order (no endianness conversion). |
| `src/core/risk/fast_risk_checker.hpp` | `struct RiskLimits`, `enum class RiskRejectReason`, `class FastRiskChecker` with `set_limits`, `check_order(side, shares, price, bbo_ref_price)`, `on_fill(side, shares)`, `current_position()`. | Checks max qty, notional (`shares*price/10000`), projected position, and fat-finger price band around `bbo_ref_price`. Token-bucket fields (`last_token_tsc_`, `tokens_`, `tsc_cycles_per_token_`) and `max_orders_per_sec` exist but are not used; `RATE_LIMIT_EXCEEDED` is never returned. `on_fill` mutates position. |

## 7. Strategy, Simulated Execution, and PnL

| File | Key types / API | Role and notes |
| :--- | :--- | :--- |
| `src/core/strategy/strategy.hpp` | `class Strategy`: protected `PositionManager pos_mgr_`, `bool stop_requested_`; public virtual destructor, `get_position_manager`, `get_pnl(book_mgr)`, `should_stop`, `request_stop`. | Base class holds common position/stop state. Callbacks are **not** declared in the base; `HFTEngine<StrategyType>` expects the concrete type to provide `on_event`, `on_order_book_update`, `on_trade`. |
| `src/core/strategy/market_maker.hpp` | `class SimpleMarketMaker : public Strategy`: constructor takes `std::vector<std::string>`; implements `on_event`, `on_order_book_update`, `on_trade`. | Reference strategy. Only processes locates marked active via matching `R` directory messages. Combined edge signal from microprice, 5-level imbalance, OFI z-score, and trade-imbalance EMA; fixed 100-share quotes at best bid/ask with position/edge filters; routes simulated orders through `VirtualMatcher`; stops engine if total PnL ≤ −2000.0 (`STOP_LOSS`). |
| `src/core/strategy/virtual_matcher.hpp` | `class VirtualMatcher`: `place_order(locate, side, price, qty, total_ahead, pos_mgr, book)`, `on_message(event, pos_mgr, manager)`, `on_trade(locate, price, qty, pos_mgr)`. | Simulated execution/queue model with one virtual bid and ask per locate (65,536 array). Immediately fills marketable orders; tracks `volume_ahead` for passive orders; reacts to executions/cancels/deletes/replaces using the pre-update order lookup; applies trade prints against matching virtual quotes. |
| `src/core/strategy/position_manager.hpp` | `class PositionManager`: `on_fill(locate, qty, price, is_buy)`, `get_position(locate)`, `get_all_active_positions()` (returns `ActivePosition { locate, const Position& }` entries referencing positions in the internal array). | Heap-allocated `std::array<Position, 65536>` + active-locate list/bitmap. `get_all_active_positions` allocates and fills a new `std::vector` on each call (used by PnL computation); the vector's entries hold references into the manager's lifetime-owned array. |
| `src/core/strategy/pnl_tracker.hpp` | `class PnLTracker`: static `calculate_pnl(const PositionManager&, const OrderBookManager&)`. | Sums realized PnL and marks open positions to the book mid price (if both sides exist), then divides realized/unrealized by 10000.0. Calls `const_cast` + `get_or_create_book(locate, ' ')` for each active locate (which can lazily create a book with a blank category). |

## 8. Metrics

| File | Contents | Notes |
| :--- | :--- | :--- |
| `src/core/metrics/latency_harness.hpp` | `metrics::TscClock` (singleton `instance()`, `calibrate(sleep_ms=50)`, `now_cycles()` using `__rdtscp` on x86_64/MSVC else `steady_clock`, `cycles_to_ns()`, `cycles_per_ns()`); `LatencyHistogram<MaxNs>` (100,000 direct 1 ns buckets, `record_cycles`, `record_ns`, `compute_stats`, `print`, `reset`); `LatencyTraceRecord`; `LatencyTraceBuffer<Capacity>`. | Used by latency benchmarks. `MaxNs` template parameter is unused; durations ≥ 100,000 ns go to `overflow_count_` and are not scanned for percentiles. Calibration sleeps 50 ms; singleton constructor also calibrates. See [BENCHMARKS_AND_TESTS.md §5](BENCHMARKS_AND_TESTS.md#5-measurement-infrastructure-and-common-caveats). |

## 9. Executables

| Target | Source | Main responsibilities |
| :--- | :--- | :--- |
| `hft_engine` | `src/main.cpp` | On Linux: `mlockall(MCL_CURRENT|MCL_FUTURE)`, prefault 2 MiB stack. Parses CLI (`--shm`/`--dma`, `--iface`/`-i`, `--cpu`/`-c`, `--queue`/`-q`, `--no-zero-copy`/`--copy`, `--help`, optional positional target). Creates `SimpleMarketMaker` with a hard-coded list of 104 symbols, installs `SIGINT`/`SIGTERM` handlers that call `request_stop()`, creates `HFTEngine<SimpleMarketMaker>`, adds all 104 tickers to the manager whitelist, then runs shared-DMA or AF_XDP mode. Prints runtime, realized/unrealized/total PnL, and `Symbols Active` (always the configured ticker-list size). |
| `market_feeder` | `src/feeder/market_feeder.cpp` | CLI: `--file`, `--shm [name]`, `--iface`, `--ip`, `--port`, `--cpu`/`-c`, `--rate`, `--count`, `--synthetic`, `--help`. Shared-memory mode attaches to the channel or creates it if missing, waits for `engine_ready`, then replays a 2-byte big-endian length-prefixed ITCH file or generates 36-byte synthetic Add Orders for locate `1` and copies each into UMEM frames, enqueueing into `rx_ring`. UDP/network mode sends synthetic Add Orders via `SOCK_DGRAM` to `dest_ip:port`; `--iface` is display-only. Installs signal handlers for clean stop, pins to `--cpu` (default 2), optional approximate `--rate` throttling and `--count`. |

## 10. Tests, Benchmarks, and Scripts (Index)

- Registered tests: `tests/orderbook_test.cpp`, `tests/bitset_test.cpp`,
  `tests/strategy_test.cpp`, `tests/object_pool_test.cpp`.
- Unregistered tests/utilities: `tests/queue_test.cpp`, `tests/spmc_queue_test.cpp`,
  `tests/timer_test.cpp`, `tests/itch_parser_test.cpp`,
  `tests/network_zero_copy_test.cpp`, `tests/test_itch.cpp`,
  `tests/window_test.cpp`.
- Registered benchmarks: `benchmarks/full_system_benchmark.cpp`,
  `realistic_itch_benchmark.cpp`, `zero_copy_benchmark.cpp`,
  `queue_benchmark.cpp`, `tick_to_trade_benchmark.cpp`,
  `full_tick_to_wire_benchmark.cpp`.
- Unregistered benchmarks: `benchmarks/pure_dma_latency_benchmark.cpp`,
  `benchmarks/network_latency_benchmark.cpp`.
- Historical notes: `BENCHMARK_LOGS.md`, `benchmarks/OPTIMIZATIONS.md`.
- Scripts: `scripts/build_and_tune.sh`, `scripts/build_and_run.sh`,
  `scripts/tune_low_latency.sh`, `scripts/setup_veth.sh`.

Details, caveats, and historical results are in
[BENCHMARKS_AND_TESTS.md](BENCHMARKS_AND_TESTS.md).

## 11. Ownership and Concurrency Summary

| Resource | Owner | Sharing / synchronization |
| :--- | :--- | :--- |
| `OrderBookManager` (books, pools, whitelist) | `HFTEngine` instance | Single engine thread; no locks; `SingleThreadedObjectPool` has no atomics. |
| `Order` / `PriceLevel` pools | `OrderBookManager`; borrowed by every `OrderBook` | Allocated at manager construction; slots returned on delete/cancel-to-zero. `OrderBook` holds references, so it must not outlive the manager. |
| `Order current_order_` | `HFTEngine` | Reused for every message; overwritten fields (`price`, etc.) persist across messages if the new message does not set them (notably `E`). |
| `ITCHParser::interest_mask_` | Process-global static | Mutated by `init()`, `clear_interest()`, `set_interest()`; read in `parse()`. Multiple engines/ managers in one process share it. |
| `OrderBookManager::dispatch_` | Process-global static | Initialized lazily on first manager construction. |
| `SimpleMarketMaker` state, `VirtualMatcher` orders, `PositionManager` array | Strategy / `HFTEngine` | Single engine thread; no locks. |
| `SharedDmaChannel` mapping | Engine owns/creates; feeder attaches (or can create) | Two processes map the same `SharedDmaLayout`; rings use acquire/release atomics; `engine_ready`/`should_stop`/counters are atomics. Payload frames are written by feeder and read by engine through ring publication ordering. |
| `market_feeder` file/socket resources | Feeder process | Local to feeder; signal flag `g_running` is `volatile bool`. |
| `XdpUmem` / UMEM buffers | `LinuxAfXdpSocket`, `ZeroCopyMarketDataReceiver`, `ZeroCopyOrderTransmitter` | Own allocation, freed in destructor/cleanup. |
| `ObjectPool<T,N>` | Caller (e.g., concurrent test) | Lock-free Treiber stack with `TaggedPtr` CAS; not used by the current engine hot path, which uses `SingleThreadedObjectPool`. |
| `metrics::TscClock` | Process-global singleton | Calibrated once at construction (and on explicit `calibrate()` calls); read-only afterward. |

## 12. Extension Points

### Add or replace a strategy

1. Derive from `Strategy` or provide the same public surface (`pos_mgr_`,
   `should_stop()`, `request_stop()`, `get_pnl()`).
2. Implement the callback signatures called by `HFTEngine<StrategyType>`:
   `on_event(const Order&, const OrderBookManager&)`,
   `on_order_book_update(uint16_t, const OrderBook&, const OrderBookManager&)`, and
   `on_trade(uint16_t, double, uint32_t)`.
3. Instantiate `HFTEngine<YourStrategy>` in an executable (see `src/main.cpp`). Because
   `HFTEngine` is a template and calls concrete methods directly, no virtual dispatch or
   registration is involved; the methods must exist at compile time.
4. Keep callbacks allocation-free on the hot path; note `get_pnl()` currently allocates
   a `std::vector` of active positions per call.

### Add an ITCH message type or handler

1. Add a `parse_*` helper and a `switch` case in `ITCHParser::parse`
   (`src/core/data/itch_file_parser.hpp`), respecting the locate interest check if the
   message has a locate at bytes 1–2.
2. Add the type to `HFTEngine::is_processable` (so raw frames aren't mistaken for
   Ethernet encapsulation) and to `trade_map_` in `HFTEngine::is_trade` if it should
   trigger `on_trade`.
3. Add a handler to `OrderBookManager::dispatch_` in the constructor (and a
   `dispatch_*` method) plus the corresponding `OrderBook` operation if it mutates book
   state. Directory messages (`R`-style) need special handling before the dispatch table
   because they may create books/update the whitelist and return `nullptr`.
4. Update `src/core/orderbook.hpp` index/level logic as needed, and extend tests and
   docs (including the `B`/`C`/`E` caveats).

### Change sizing or geometry

- Edit `src/core/config.hpp`. Be aware that `OrderBookMemory` embeds
  `keys`/`orders` at `INDEX_SIZE`, `price_levels` at 2 × `PRICE_WINDOW`, and the
  `HierarchicalBitset` is hard-coded to 1,000,000 bits, so `PRICE_WINDOW` must match
  the bitset's `L0_SIZE` unless that class is also changed.
- Per-book memory scales with `INDEX_SIZE` and `PRICE_WINDOW`; pools scale with
  `MAX_ORDERS` and `MAX_PRICE_LEVELS` and are allocated eagerly in
  `OrderBookManager` construction.
- Shared-memory layout compatibility requires engine and feeder to be built from the
  same headers/constants and ABI (native endianness and struct padding are not
  versioned/negotiated).

### Feed custom data into the engine

- **Shared memory:** start the engine first; either use `market_feeder --file` with
  SoupBinTCP-style 2-byte big-endian length-prefixed ITCH messages, or write directly
  into `SharedDmaLayout` using `SharedDmaChannel` (`rx_ring().enqueue(addr, len)` and
  copy into `get_frame(addr)`). Include `R` Stock Directory messages for whitelisted
  symbols so the interest mask and strategy activation are set.
- **AF_XDP:** attach an external XDP redirect/BPF program that steers packet payloads
  into the XSK bound to the chosen interface/queue; feed Ethernet/IPv4/UDP-wrapped ITCH
  payloads. The repository itself provides no redirect program.
- **In-process tests/benchmarks:** call `HFTEngine::process_message` directly with raw
  ITCH payloads (and optionally initialize/choose parser interest as needed).

### Connect live order execution

`FastRiskChecker`, `OuchOrderTemplate`, and `ZeroCopyOrderTransmitter` are present but
not connected to `HFTEngine`. A live integration would need to:

- add an execution/order-gateway component invoked from strategy callbacks or the engine
  loop (after risk checks) instead of `VirtualMatcher`;
- add an AF_XDP TX path (bind a TX-capable XSK, populate TX descriptors, handle
  completion ring and `XDP_USE_NEED_WAKEUP` kicks) or a UDP/TCP OUCH session;
- implement byte-order conversion/session framing appropriate to the exchange;
- enforce the currently unused rate-limit token bucket and wire position updates back
  from execution reports.

### Add tests or benchmarks

- Register a target in `CMakeLists.txt` with `add_hft_test(name path)` (it currently
  only calls `add_executable` + links `hft_core`; `enable_testing()`/`add_test()` are
  absent). Run test binaries directly; use a non-`NDEBUG` build so `assert` is active.
- Other sources under `tests/` and `benchmarks/` show the manual-compile style; include
  paths need `-Isrc -Isrc/core` (or `-Isrc` plus the include prefix used by that file),
  and link `-pthread` plus libbpf/libxdp on Linux when the engine/network headers are
  included.
