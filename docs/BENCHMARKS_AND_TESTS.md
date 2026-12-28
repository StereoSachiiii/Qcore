# Benchmarks and Tests

> Legacy `hft-engine` documentation. QuantCore verification gates live in [design/migration.md](../design/migration.md) and [design/reference.md](../design/reference.md). This document applies until the legacy engine is removed in Phase 4.

This document inventories every test and benchmark source in the repository, explains
what each one actually measures, states which targets `CMakeLists.txt` builds, and
records the historical performance results together with their caveats.

The repository's original performance notes are still available in
[`BENCHMARK_LOGS.md`](../BENCHMARK_LOGS.md) and
[`benchmarks/OPTIMIZATIONS.md`](../benchmarks/OPTIMIZATIONS.md). Where those files and
this document differ, this document describes the **current code as written** and
explicitly identifies stale or inconsistent claims in the older notes.

## 1. Quick Commands

```bash
# Configure and build all registered targets
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

# Run the three benchmarks used by the helper script
./scripts/build_and_run.sh benchmark

# Or run registered benchmarks directly
./build/full_system_benchmark
./build/realistic_itch_benchmark
./build/zero_copy_benchmark
./build/queue_benchmark
./build/tick_to_trade_benchmark
./build/full_tick_to_wire_benchmark
```

There is **no CTest integration**: `CMakeLists.txt` defines an `add_hft_test()` helper
that only calls `add_executable()`, and never calls `enable_testing()` or `add_test()`.
Run the test binaries directly. Because the tests use `assert`, build them in a
configuration that does **not** define `NDEBUG` (for example `Debug`); CMake still adds
the project's `-O3` flags, but the assertions remain active.

```bash
cmake -B build-tests -DCMAKE_BUILD_TYPE=Debug
cmake --build build-tests -j"$(nproc)" \
  --target orderbook_test bitset_test object_pool_test strategy_test

./build-tests/orderbook_test
./build-tests/bitset_test
./build-tests/object_pool_test
./build-tests/strategy_test   # currently has a pre-existing failure
```

The `.cpp` files under `tests/` that are not registered in `CMakeLists.txt` must be
compiled manually if needed (for example with `g++ -std=c++23 -Isrc -Isrc/core ...`).
`test_itch.cpp` and `window_test.cpp` are not tests of the engine; see the inventory.

## 2. Test Inventory

### 2.1 Registered test targets

| Target | Source | What it checks | Current status / notes |
| :--- | :--- | :--- | :--- |
| `orderbook_test` | `tests/orderbook_test.cpp` | Basic add/cancel/delete on an `OrderBook`: bid/ask best price and quantity, partial cancel, delete of an ask, bid price ordering, and out-of-window add rejection after base price is set by the first add. | Reported passing in `benchmarks/OPTIMIZATIONS.md`. Uses 4M/500K pools (large allocations) and assertion checks only; does not cover replace, index collisions, duplicate refs, OFI, or ask-side sorting beyond the basic case. |
| `bitset_test` | `tests/bitset_test.cpp` | `HierarchicalBitset` set/reset/`find_first`/`find_last` on empty, basic, boundary indices (`0`, `999999`), and 1,000 random sets followed by removing half. | Reported passing. It does not directly assert `find_next`/`find_prev` or all internal summary invariants. |
| `object_pool_test` | `tests/object_pool_test.cpp` | `ObjectPool<int64_t, 1024>` with 8 threads × 100,000 allocate/deallocate iterations, checking all slots return (`available() == N`); `SingleThreadedObjectPool` allocate-all, exhaustion (`nullptr`), and return-all. | Reported passing. The concurrent test is a high-contention (`N=1024`) ABA stress; `int` would fail the pool's `sizeof(T) >= sizeof(void*)` static assertion, hence the test uses `int64_t`. |
| `strategy_test` | `tests/strategy_test.cpp` | `PositionManager` buy 100 @ 150.00, sell 50 @ 155.00; expects `net_qty == 50` and `realized_pnl == 250.0`. Then adds a book at 1,590,000/1,610,000 and expects `PnLTracker` realized PnL to be `250.0`. | **Known pre-existing failure** (also noted in `benchmarks/OPTIMIZATIONS.md`). See the explanation below. |

#### Why `strategy_test` fails

There are two mismatches in the current code and test:

1. **Partial-close arithmetic in `Position::update_on_fill`:** after a long 100-share
   position, selling 50 shares sets `closing_qty = 50` and `signed_fill_qty = -50`. The
   code computes `remaining_qty = signed_fill_qty + (is_buy ? closing_qty : -closing_qty)`
   = `-50 + -50 = -100`, then assigns `net_qty = -100`. The expected result is
   `net_qty == 50`; the assertion fails here first.
2. **Price scaling mismatch:** `PnLTracker::calculate_pnl` divides realized/unrealized
   totals by `10000.0` (assuming raw ITCH four-decimal prices), while the test supplies
   dollar prices (`150.00`, `155.00`, etc.) and expects dollar PnL. Even after the
   position arithmetic is fixed, `summary.realized` would be `250.0 / 10000.0 = 0.025`
   instead of `250.0`, unless the test and tracker agree on units.

Until both are addressed, treat `PositionManager`/`PnLTracker` behavior as reference
logic and the test as a known failing regression signal rather than a passing test.

### 2.2 Tests present in the tree but not registered in CMake

| Source | What it does | Status / caveats |
| :--- | :--- | :--- |
| `tests/queue_test.cpp` | SPSC queue tests: push/pop, pop on empty, full queue behavior (capacity 4 holds 3 due to reserved slot), and wrap-around over 10 rounds. Covers `core/queue.hpp` `SPSCQueue`. | Not registered. Compiles as a standalone test with `-Isrc`. |
| `tests/spmc_queue_test.cpp` | `SPMCQueue` basic push/pop and a 4-consumer, single-producer test with 100,000 integers; checks sum and count. | Not registered. Needs `-pthread`. |
| `tests/timer_test.cpp` | Measures a 10 ms `sleep_for` with `Timer` and prints pass/fail if elapsed is 9–20 ms. Always returns 0 even when the check fails. | Not registered; diagnostic print rather than a hard-failing test. |
| `tests/itch_parser_test.cpp` | Parses synthetic messages for `A`, `E`, `X`, and `U`, checks selected fields/locate/shares/refs/price, then times 1,000,000 parses after warm-up and prints throughput. Include path uses `"src/core/..."`, so manual builds need the repository root on the include path. | Not registered. Reads fixed offsets without validating lengths, like the production parser. Not a complete message-type test. |
| `tests/network_zero_copy_test.cpp` | Loopback UDP integration-style test: sends 100,000 Synthetic Add Order packets over `127.0.0.1:19999` while a receiver thread pulls `recv` into a 32 MiB UMEM via fill/rx rings, parses frames, and checks that at least one packet arrived and the last received order ref equals `1,000,000 + 100,000`. Punishes packet loss with failure. | Not registered. It tests a userspace UDP socket plus the `ZeroCopyMarketDataReceiver` rings, **not AF_XDP**. Includes POSIX `fcntl`/`close` calls even on the Windows branch, so it is not portable as written. A UDP burst can drop packets, making the strict last-ref check flaky under load. |
| `tests/window_test.cpp` | A Windows `MessageBoxA(nullptr, "Hello, Windows!", "My App", MB_OK)` demo. | Not a test of the engine and not registered; Windows-only GUI code. |
| `tests/test_itch.cpp` | Generates a `test.itch` file in the current directory containing three length-prefixed messages: `S` (Start of Messages), `A` (buy AAPL 100 @ 150.50), and `D` (delete). | Not a test harness and not registered. It is a small sample-data generator. The generated file has no `R` Stock Directory message, so it is not sufficient for a whitelisted main-engine run by itself. |

## 3. Registered Benchmark Targets

All registered benchmarks are built by the default target set. They are standalone
programs, not a microbenchmark framework; each prints its own statistics and returns 0.

### 3.1 `full_system_benchmark` (`benchmarks/full_system_benchmark.cpp`)

- **Purpose:** measures the in-process hot path through `HFTEngine::process_message`
  with a `NoOpStrategy`: ITCH parse, `on_event`, order book update, callback, and a
  top-of-book read used as a checksum escape.
- **Workload:** 1,000,000 pre-generated 36-byte messages for stock locate `0x0123`
  (291). Every four messages: two `A` adds (indices `i % 4 == 0` and `3`), one `D`
  delete (index `1`), and one `C` cancel (index `2`). Order refs are created with
  `memcpy` from a host `uint64_t` and quantities/prices are also written with `memcpy`.
  Warm-up is 10,000 messages. Timed loop processes all 1,000,000 messages and every
  iteration reads `book->best_bid() ^ book->best_ask()` into a volatile checksum.
  A compiler barrier prevents elimination; the checksum is printed.
- **Outputs:** total time, `ns/msg`, `M msgs/sec`, checksum.
- **Caveats:**
  - No network, no strategy logic (NoOp), no `VirtualMatcher`, no risk, and no P&L.
  - The synthetic fields are written in host byte order while `ITCHParser` reads ITCH
    fields big-endian. The numeric refs/prices/qty are byte-swapped from the labels in
    the generator, though adds and follow-up deletes/cancels use the same byte pattern
    and therefore still correlate with each other.
  - The timed loop includes the `get_book(0x0123)`, `best_bid()`, `best_ask()`, and
    checksum work every iteration, not just message processing.
  - Parser interest mask is initialized to all-true; no whitelist is installed.

### 3.2 `realistic_itch_benchmark` (`benchmarks/realistic_itch_benchmark.cpp`)

- **Purpose:** parser microbenchmark comparing a cache-hot fixed message with a large
  random buffer and a simulated array update.
- **Workload:** 10,000,000 messages in three sections:
  1. **Synthetic L1:** one aligned 40-byte buffer with byte 0 = `'A'` and deterministic
     bytes elsewhere; 100,000 warm-up parses, then 10M parses; labeled
     "UNREALISTIC - L1 cache hit 100%, branch prediction 100%".
  2. **Diverse data, large buffer:** allocates `40 * 10,000,000 = 400 MB`; first byte is
     randomly `'A'` or `'D'`, remaining bytes are random 0–255; parses all 10M while
     accumulating `order_ref` and shifted-price checksums.
  3. **"With order book operations (simulated)":** another 400 MB random buffer; parses
     and writes each parsed `Order` into `std::vector<Order>(10000)` at index
     `order_ref % 10000`, then checksums. This is **not** the real `OrderBook`.
- **Outputs:** per-message ns, throughput, data size, checksums.
- **Caveats:** random bytes are mostly not valid ITCH semantics (e.g., arbitrary locate,
  side, price, share values), so this measures parser branch/cache behavior on random
  input rather than a realistic ITCH stream. The "order book operations" section is just
  a random array overwrite, not an `OrderBook` update. It allocates hundreds of MB and
  is not part of `build_and_run.sh benchmark`.

### 3.3 `zero_copy_benchmark` (`benchmarks/zero_copy_benchmark.cpp`)

- **Purpose:** measures `ZeroCopyMarketDataReceiver` UMEM enqueue/dispatch plus in-place
  parsing, without a real NIC or AF_XDP socket.
- **Workload:** initializes a 32 MiB UMEM (2 MiB hugepages requested, falls back to
  standard allocation), creates the order and level pools and an `OrderBook` (the book
  is not mutated by the loop), fills all 8,192 UMEM frames with the same synthetic
  40-byte Add Order packet (fields written via host-endian stores), and processes
  5,000,000 messages. Each outer iteration enqueues up to 64 descriptors into
  `rx_ring`, then calls `poll_and_dispatch` with the same batch size; the callback parses
  the frame and discards the result. Measures wall clock around the whole loop.
- **Outputs:** total messages, total time, average ns/msg, throughput in M msgs/sec.
- **Caveats:** "zero-copy" here is the UMEM software ring and in-place parse, not a
  kernel-bypass NIC path. It does not update the order book or verify that parsing
  produced an accepted message. Enqueue/ring bookkeeping is included in the average.
  Despite allocating an `OrderBook`, no book operation is timed.

### 3.4 `queue_benchmark` (`benchmarks/queue_benchmark.cpp`)

- **Purpose:** measures `SPSCQueue<int, 1024>` latency and throughput, plus batch
  throughput for `SPSCQueue<int, 65536>`.
- **Workload:**
  - **Latency:** 100,000,000 iterations; each iteration starts `Timer`, pushes an `int`,
    pops it, stops the timer, and appends the ns value to `std::vector<uint64_t>`.
    Reserves space for 100M `uint64_t` entries (800 MB).
  - **Throughput:** producer thread and consumer thread exchange 10,000,000 messages
    through an `SPSCQueue<int, 1024>`; busy-spins with `yield()` on full queue; prints
    duration, M msgs/sec, and average ns/msg over all messages.
  - **Batch throughput:** `SPSCQueue<int, 65536>`, 10,000,000 messages pushed/popped in
    batches of 64 using `try_push_batch` / `try_pop_batch`; reports the same metrics.
- **Caveats:** the latency loop measures single-thread push+pop including `Timer`
  start/stop overhead and vector append, and requires ~800 MB of contiguous virtual
  memory (pages touched as the vector fills). The threaded tests are not CPU-pinned and
  include scheduling/contention noise. `benchmarks/OPTIMIZATIONS.md` itself notes that
  queue results can swing due to CPU frequency/background load; note also that
  `queue_benchmark` does not use `ObjectPool`, so the earlier optimization commentary
  attributing queue changes to pool changes is not demonstrated by this benchmark.

### 3.5 `tick_to_trade_benchmark` (`benchmarks/tick_to_trade_benchmark.cpp`)

- **Purpose:** measures software timestamps around simulated DMA arrival → parse →
  order book add → "strategy decision" (read `best_bid()`).
- **Workload:** 500,000 samples after 10,000 warm-up iterations. Pre-populates all 8,192
  UMEM frames with Add Order frames (host-endian numeric stores). Each iteration reads
  `t_wire = TscClock::now_cycles()`, enqueues one descriptor, calls
  `poll_and_dispatch` with batch size 1, parses, calls `book.apply_add(...)`, reads
  `book.best_bid()`, records timestamps, and stores a `LatencyTraceRecord` during the
  measured region (after warm-up). Two `LatencyHistogram<100'000'000>` instances record
  wire→book-updated and wire→decision.
- **Outputs:** percentile tables for "WIRE-TO-ORDERBOOK" and "TICK-TO-TRADE" (samples,
  min, mean, p50/p90/p99/p99.9/p99.99, max).
- **Caveats:**
  - There is no `SimpleMarketMaker` or actual trade decision here, despite the include
    and label; the "decision" is just reading `best_bid()` into a local variable.
  - "Wire arrival" is a TSC read immediately before a software ring enqueue in the same
    thread; there is no DMA, NIC, kernel, or multi-core handoff.
  - The synthetic packets use host-endian field writes while the parser reads
    big-endian, and the fixed price window is based on the first parsed add. As a
    result, many synthetic adds can be rejected as out-of-window (or parsed with
    byte-swapped prices), so the measured book-update mix is not a realistic order flow.
  - Only Add Orders are exercised; no cancels, deletes, executions, strategy, risk, or
    egress.
  - Trace records are populated but never printed by this program.

### 3.6 `full_tick_to_wire_benchmark` (`benchmarks/full_tick_to_wire_benchmark.cpp`)

- **Purpose:** extends the previous synthetic RX/book path with pre-trade risk, OUCH
  order formatting, and a software TX ring, measuring wire-in to wire-out in TSC
  cycles converted to ns.
- **Workload:** 500,000 samples after 10,000 warm-up iterations. Initializes a
  `ZeroCopyMarketDataReceiver` and a `ZeroCopyOrderTransmitter` (32 MiB TX UMEM, firm
  `"PROP"`, symbol `"AAPL"`, capacity `'P'`). Risk limits are relaxed for position and
  notional to `100,000,000` (qty limit stays 10,000 shares; fat-finger band default
  500 bps). Per iteration:
  1. `t_wire = now_cycles()`; enqueue one synthetic Add Order descriptor.
  2. RX `poll_and_dispatch` (batch 1): parse, `book.apply_add`, read `best_bid()`.
  3. `tx_engine.send_order('B', 100, best_bid, best_bid)`: risk check, patch the 39-byte
     OUCH template into the TX UMEM frame, enqueue TX descriptor, update risk position
     via `on_fill`.
  4. `t_wire_egress = now_cycles()`; dequeue one descriptor from the TX ring to simulate
     the NIC draining it.
  If `send_order` returns true, record `t_wire → t_wire_egress` in a
  `LatencyHistogram<100'000'000>`.
- **Outputs:** "FULL TICK-TO-WIRE (NIC DMA In -> Book -> Risk -> OUCH Frame -> NIC TX
  Ring)" percentile table.
- **Caveats:**
  - This is a software ring/TX-buffer benchmark, not AF_XDP or NIC TX completion.
  - The OUCH message is a packed host-order struct written directly to memory; there is
    no byte-order conversion or exchange session handshake, and the template is used
    only here (not by the live engine).
  - Same host-endian synthetic RX fields and fixed-price-window caveat as
    `tick_to_trade_benchmark`.
  - Risk `on_fill` is called when the order is enqueued, so `current_position_` grows
    monotonically as if every order filled; the benchmark raises limits to avoid
    rejection. Rate limiting is not implemented in `FastRiskChecker`.
  - The "strategy signal trigger" is only `best_bid`; no real market-making strategy.

### 3.7 Unregistered benchmark sources

These files exist under `benchmarks/` but are not referenced by `CMakeLists.txt`:

| Source | What it does | Notes / caveats |
| :--- | :--- | :--- |
| `benchmarks/pure_dma_latency_benchmark.cpp` | 500,000 samples after 10,000 warm-up; TSC (`__rdtscp`) measured from just before `rx_ring().enqueue` through `poll_and_dispatch` callback parse + `book.apply_add`; stores doubles, sorts, prints p50/p90/p99/p99.9/min/mean. | Unregistered. Same synthetic host-endian packet and software-ring caveats; `receiver.init(true)` return value is ignored. |
| `benchmarks/network_latency_benchmark.cpp` | UDP loopback on port `19998`; sender embeds low 48 bits of TSC into the ITCH timestamp field of 200,000+10,000 synthetic Add Order packets and sends to `127.0.0.1`; receiver reads into UMEM via `recv`, dispatches, computes `(rx_tsc - tx_tsc)` at callback entry and records latencies if warm-up complete and fewer than 200,000 samples. Prints min/p50/avg/p90/p99/p99.9/max. | Unregistered. It uses a normal UDP socket and `recv` (not AF_XDP); `rx_tsc` is taken at callback start **before** parsing and order-book update, so the printed number is not a full wire-to-book latency despite the title/comments. POSIX `fcntl`/`close` are used even in the Windows branch, so it is Linux-focused. |

## 4. Historical Results in the Repository

The numbers below are copied from the repository's historical files. They are **not**
reproduced by this documentation task and should be treated as environment-specific
snapshots. The logged environment is an i5-11400H (6C/12T, 48 KiB L1d/core, 1.25 MiB
L2/core, 12 MiB shared L3), Linux x86_64, GCC 15.2.0 (`-std=c++23 -O3 -march=native
-mtune=native -DNDEBUG`), with 2 MiB hugepages, `mlockall`, and the logged system
tuning.

### 4.1 `BENCHMARK_LOGS.md` summary table ("Baseline vs Optimized Pipelined Prefetch")

| Stage / benchmark | Baseline (no prefetch) | Pipelined prefetch | SoA table + switch parser + flags | Reported net change |
| :--- | ---: | ---: | ---: | :--- |
| Full system parser + order book | 40.50 ns/msg | 28.91 ns/msg | **13.11 ns/msg** (76.23M msg/s) | −67.6% |
| Zero-copy ingest & parse (UMEM) | 28.50 ns/msg | 22.87 ns/msg | **21.50 ns/msg** (46.51M msg/s) | −24.6% |
| Wire-to-orderbook min | 35.00 ns | 27.00 ns | **26.00 ns** | −25.7% |
| Wire-to-orderbook p50 | ~68.00 ns | 45.00 ns | **41.00 ns** | −39.7% |
| Tick-to-trade decision p50 | ~79.00 ns | 54.00 ns | **50.00 ns** | −36.7% |
| Full tick-to-wire min | ~38.00 ns | 23.00 ns | **17.00 ns** | −55.3% |
| Full tick-to-wire p50 | ~84.00 ns | 51.00 ns | **49.00 ns** | −41.7% |
| Full tick-to-wire p99.99 | ~1,850.00 ns | 651.00 ns | **758.00 ns** | −59.0% tail |

### 4.2 `BENCHMARK_LOGS.md` detailed run logs (section 2)

| Benchmark | Workload | Reported result |
| :--- | :--- | :--- |
| Full System Benchmark | 1,000,000 iterations | Total 28.9065 ms; **28.91 ns/msg**; 34.59M msgs/sec |
| Zero-Copy Hugepage Ingest | 5,000,000 messages | Total 114.367 ms; **22.87 ns/msg**; 43.72M msgs/sec |
| Wire-to-OrderBook | 500,000 samples | Min 27 ns; mean 56.99 ns; **p50 45 ns**; p90 95; p99 284; p99.9 449; p99.99 683; max 15,256 ns |
| Tick-to-Trade | 500,000 samples | Min 36 ns; mean 65.93 ns; **p50 54 ns**; p90 104; p99 293; p99.9 460; p99.99 831; max 15,265 ns |
| Full Tick-to-Wire | 500,000 samples | Min 23 ns; mean 59.63 ns; **p50 51 ns**; p90 101; p99 276; p99.9 450; p99.99 651; max 16,954 ns |

### 4.3 `benchmarks/OPTIMIZATIONS.md`

| Benchmark | Before | After | Notes from the file |
| :--- | ---: | ---: | :--- |
| Queue p50 latency | 44 ns | 19 ns | The author notes swings are likely a mix of allocator/CAS effects and system variance (CPU frequency, background load). |
| Queue p99 latency | 76 ns | 30 ns | |
| Queue throughput | 12.3M msg/s | 46.9M msg/s | Reported as 3.8× |
| Full system latency | 62.9 ns/msg | 62.4 ns/msg | Almost no change; the escape (`best_bid() ^ best_ask()` every iteration) is said to cost ~20 ns and dominate. |
| Tests | — | — | `orderbook_test`, `bitset_test`, `object_pool_test` pass; `strategy_test` has a pre-existing assertion failure. |

The file also describes lazy OFI computation (only recompute when top-of-book changes),
returning the book pointer from `process_order`, switching `OrderBookManager` to
`SingleThreadedObjectPool`, and removing zero-initialization from pool allocation.

### 4.4 Inconsistencies and stale statements to be aware of

These are worth knowing before quoting any single number:

1. **Root README parsing number:** the original README says "parsing (zero-copy DMA):
   ~2.2ns / msg (43.7M msg/s)". The logged detailed run says **22.87 ns/msg** at
   43.72M msgs/sec; 2.2 ns would correspond to roughly 455M msgs/s. The "2.2" appears to
   be a decimal-point/typo error for 22.87 ns.
2. **Full-system number:** the README says "~28.9 ns / msg (34.6M msg/s)", which matches
   the detailed section-2A run and the pipelined-prefetch column, while the summary
   table's newest column reports **13.11 ns/msg / 76.23M msg/s**. The repo does not
   record which binary/flags produced each column, so both are historical snapshots.
3. **Tick-to-wire number:** the README reports p50 **51 ns**, min **23 ns**, matching the
   detailed section-2D run. The summary table's optimized column reports p50 **49 ns**
   and min **17 ns**, and its p99.99 goes from 651 ns (detailed) to 758 ns (summary).
   These are different runs/versions.
4. **`BENCHMARK_LOGS.md` engineering analysis index geometry:** section 3 describes an
   order book hash table of `2^20` slots (`1,048,576` entries × 16 B = 16 MB). The
   current `config::INDEX_SIZE` is `1 << 18` (`262,144` slots) with parallel
   `uint64_t keys[]` and `Order* orders[]` arrays (about 4 MiB total per book). The
   analysis reflects an older geometry; the software-pipelining/prefetch explanation
   is still conceptually useful but should not be taken as a description of the
   current table size.
5. **`BENCHMARK_LOGS.md` stack prefaulting/tuning description:** the current `main.cpp`
   prefaults a 2 MiB stack buffer, not 8 MiB as the log's environment line says. The
   8 MiB figure may refer to an earlier version or system stack setting.
6. **What the detailed benchmark numbers actually include:** as described in section 3,
   the "full system" benchmark has a NoOp strategy and no networking; the "tick-to-trade"
   benchmark does not invoke `SimpleMarketMaker`; the "tick-to-wire" benchmark uses a
   software TX ring and a synthetic OUCH struct rather than a live exchange/AF_XDP path.
   These numbers are microbenchmark indicators, not end-to-end production latency.

## 5. Measurement Infrastructure and Common Caveats

### 5.1 `TscClock`

`src/core/metrics/latency_harness.hpp` defines `metrics::TscClock`:

- Uses `__rdtscp` on x86_64/MSVC and falls back to `steady_clock` elsewhere.
- Calibrates `cycles_per_ns` and `ns_per_cycle` by sleeping 50 ms (default argument)
  between two `high_resolution_clock` readings and TSC reads. The singleton constructor
  calls `calibrate()`, and benchmarks also call `calibrate()` explicitly, so startup
  performs multiple calibration sleeps.
- `cycles_to_ns` is a double multiplication; `LatencyHistogram::record_cycles` casts the
  result to `uint64_t` (truncation).
- Calibration is a single short sleep; on systems with frequency changes, virtualization
  TSC issues, or noisy timers the conversion is approximate. TSC synchronization across
  cores is assumed (x86 invariant TSC on modern CPUs, but not verified here).

### 5.2 `LatencyHistogram` and `LatencyTraceBuffer`

- `LatencyHistogram<MaxNs>` uses `NUM_BUCKETS = 100,000` direct 1 ns buckets covering
  0–99,999 ns (just under 100 µs), plus an `overflow_count_`. The `MaxNs` template
  parameter is **not used** by the bucket layout.
- `record_ns` updates total samples, total ns, min, max, and either the direct bucket or
  overflow count. `compute_stats` computes percentiles by scanning the direct buckets
  only:
  - if a percentile is not reached within the direct buckets, `p50` falls back to the
    mean and p90/p99/p99.9/p99.99 fall back to the observed maximum;
  - `overflow_count_` is not printed or included in percentile scanning (only in the
    total mean via `total_ns_`).
  Therefore tails beyond ~100 µs are coarse and can be hidden in the percentile output;
  examine the maximum and raw trace if long tails matter.
- `LatencyTraceBuffer<Capacity>` preallocates a `std::vector` of records and stores up to
  `Capacity` records, dropping later ones. The trace buffer populated by
  `tick_to_trade_benchmark` is not printed.

### 5.3 Synthetic data and common caveats

Unless stated otherwise:

- Benchmarks simulate packets in memory; they do not use a real NIC, kernel, AF_XDP
  socket, or historical capture.
- Several benchmarks build synthetic ITCH fields with native-endian stores
  (`memcpy`/`reinterpret_cast`) while the parser reads big-endian fields. The tests that
  pack explicit big-endian bytes (for example `network_zero_copy_test` and
  `network_latency_benchmark`) avoid this, but the registered full-system/tick
  benchmarks do not.
- Synthetic message flows are highly regular and often all-Add (or a fixed four-message
  add/delete pattern), so branch predictors, caches, and the fixed price window are not
  representative of a real feed.
- None of the benchmarks checks that every parsed message was accepted by the order book
  (e.g. out-of-window drops) or that the resulting book state is economically
  meaningful.
- Latency microbenchmarks use one process/thread (except queue/UDP tests), with warm-up
  loops but no repeated trials, confidence intervals, or automated regression
  thresholds.
- Results depend heavily on CPU model, frequency scaling, pinning (`taskset`), compiler,
  LTO/PGO flags, hugepage availability, background load, and thermal state. Treat the
  logged numbers as historical and rerun on your target hardware under controlled
  conditions.
