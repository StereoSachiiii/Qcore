# hft-engine

A C++23 low-latency NASDAQ ITCH 5.0 feed handler and online simulated
market-making engine. It preallocates its hot-path memory, keeps each order book in a
cache-oriented fixed layout, and provides both a POSIX shared-memory DMA ring and a
Linux AF_XDP socket ingestion path.

> **Name note:** the repository directory is called `backtesting_engine`, but this is
> not a historical backtester. It is an online feed processor with a built-in fill
> simulator (`VirtualMatcher`).

## Documentation

| Document | Contents |
| :--- | :--- |
| [docs/README.md](docs/README.md) | Documentation index and overview |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Data flow, callbacks, ingestion modes, order book internals, memory layout, strategy/execution model, concurrency, assumptions, and limitations |
| [docs/COMPONENTS.md](docs/COMPONENTS.md) | Directory/module reference, key types and APIs, ownership, and extension points |
| [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md) | Prerequisites, CMake flags/presets, scripts, CLI reference, operating modes, troubleshooting |
| [docs/BENCHMARKS_AND_TESTS.md](docs/BENCHMARKS_AND_TESTS.md) | Test/benchmark inventory, what each measures, historical results, and caveats |
| [BENCHMARK_LOGS.md](BENCHMARK_LOGS.md), [benchmarks/OPTIMIZATIONS.md](benchmarks/OPTIMIZATIONS.md) | Original historical benchmark logs and optimization notes |

## Features

- Startup-preallocated `Order` and `PriceLevel` pools; per-book memory is a single
  4096-aligned allocation.
- Constant-time best bid/ask discovery with a four-level `HierarchicalBitset`.
- Open-addressed order-reference hash index in a structure-of-arrays layout.
- Fast big-endian ITCH 5.0 subset parser (`A/F/E/C/X/D/U/R/S/P/Q/B`).
- Two ingestion transports:
  - **Shared-DMA** — POSIX shared-memory descriptor rings between `market_feeder` and
    `hft_engine`.
  - **AF_XDP** — Linux XSK socket with hugepage UMEM, zero-copy attempt with copy-mode
    fallback.
- Reference `SimpleMarketMaker` strategy using microprice, multi-level imbalance,
  OFI z-score, and trade-imbalance signals, with `VirtualMatcher` queue-position fill
  simulation and position/PnL tracking.
- Benchmark-only building blocks for a live order path: `FastRiskChecker`,
  `OuchOrderTemplate` (39-byte OUCH 5.0 Enter Order), and `ZeroCopyOrderTransmitter`.
- Calibrated TSC timing and preallocated latency histograms.

## Quick Start (Linux x86_64)

Prerequisites: CMake ≥ 3.15, a recent GCC or Clang with C++23 support, `pkg-config`,
and `libbpf`/`libxdp` development packages (headers are included unconditionally on
Linux by the AF_XDP code). The benchmark logs were produced with GCC 15.2. See
[docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md) for package names and details.

```bash
# Configure and build all targets (default Makefiles generator; binaries land in build/)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

# Run the engine in shared-memory mode (pin to core 1)
./build/hft_engine --shm -c 1

# In a second terminal, after the engine reports it is ready, replay an ITCH file
# (2-byte big-endian length-prefixed records containing R directory messages for
# whitelisted symbols)
./build/market_feeder --file path/to/feed.itch --shm -c 2 --rate 100000 --count 1000000

# AF_XDP mode (requires a driver/setup that steers packets into the XSK)
sudo ./build/hft_engine --iface eth0 --queue 0 -c 1 --no-zero-copy
```

Helper scripts (bash, Linux):

```bash
./scripts/build_and_tune.sh [interface]   # applies system/NIC tuning, configures Release + PGO_USE, builds
./scripts/build_and_run.sh benchmark      # builds, then runs full_system / tick_to_trade / full_tick_to_wire
./scripts/build_and_run.sh shm --count 1000000
./scripts/build_and_run.sh af_xdp eth0
```

`build_and_tune.sh` may require `sudo` for tuning and does **not** generate PGO profile
data before passing `PGO_USE=ON`; see [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md).
`build_and_run.sh` uses `taskset` and assumes Makefiles/Ninja binaries directly under
`build/` (not `build/Release/`).

## Tests and Benchmarks

Registered CMake test targets: `orderbook_test`, `bitset_test`, `object_pool_test`, and
`strategy_test`. `strategy_test` currently has a known pre-existing assertion failure.
There is no CTest registration; tests use `assert`, so build them without `NDEBUG`
(for example `-DCMAKE_BUILD_TYPE=Debug`) or the assertions are compiled out:

```bash
cmake -B build-tests -DCMAKE_BUILD_TYPE=Debug
cmake --build build-tests -j"$(nproc)" --target orderbook_test bitset_test object_pool_test
./build-tests/orderbook_test
./build-tests/bitset_test
./build-tests/object_pool_test
```

Registered benchmarks: `full_system_benchmark`, `realistic_itch_benchmark`,
`zero_copy_benchmark`, `queue_benchmark`, `tick_to_trade_benchmark`,
`full_tick_to_wire_benchmark`. `scripts/build_and_run.sh benchmark` runs only
`full_system`, `tick_to_trade`, and `full_tick_to_wire`. Additional test/benchmark
sources exist under `tests/` and `benchmarks/` but are not registered in CMake.

Historical results in `BENCHMARK_LOGS.md` and `benchmarks/OPTIMIZATIONS.md` are
environment-specific snapshots, not current guarantees; some older figures and paths
in prior READMEs were inaccurate (for example the old "~2.2ns/msg" parsing claim
misplaces the decimal relative to the logged 22.87 ns/msg). See
[docs/BENCHMARKS_AND_TESTS.md](docs/BENCHMARKS_AND_TESTS.md) for a reconciled summary
and the benchmark methodology caveats.

## Important Caveats

- **Platform:** Linux x86_64 is the target for AF_XDP, POSIX shared memory, and
  low-latency tuning. Windows support in some helpers is incomplete; the full
  engine/feeder does not compile as-is on Windows.
- **Simulated execution only in `hft_engine`:** `SimpleMarketMaker` trades through
  `VirtualMatcher`. The OUCH/risk/TX path is not wired into the main engine loop.
- **Synthetic feeder and whitelist:** `market_feeder --synthetic` emits only Add Orders
  (`A`) for locate `1` with no Stock Directory (`R`) messages. `hft_engine`'s main
  whitelist clears the parser's interest mask on the first `add_to_whitelist` call, so
  that synthetic stream is dropped at parse time. Replay an ITCH file containing `R`
  messages for whitelisted symbols instead. Also start the engine before the feeder;
  `build_and_run.sh shm` sleeps a fixed 300 ms and can race with segment creation.
- **AF_XDP setup:** no XDP redirect/BPF program is included. Packets must already be
  steered into the XSK by your system. `setup_veth.sh` only creates a veth pair; the
  feeder's `--iface` option is display-only and does not bind its UDP socket.
- **Input validation:** ITCH parsers and transport unwrapping trust lengths and fixed
  offsets; malformed input can cause out-of-bounds reads. VLAN tags and IPv4 options
  are not handled during Ethernet/IPv4/UDP stripping.
- See [docs/ARCHITECTURE.md §11](docs/ARCHITECTURE.md#11-known-limitations-and-caveats)
  for the full caveat list (parser message quirks, memory footprint, histogram
  resolution, shared-memory lifecycle, and more).

## Known Gaps and Design Notes

These are carried forward from the original issue tracker, in cleaned-up form:

1. **Hash-index assumptions and observability.** Per-book order references are assumed
   not to overflow the fixed 262,144-slot `INDEX_SIZE`; there is currently no rehash
   and no probe-length instrumentation. Decide whether the fixed table is sufficient
   under real feeds (or add debug-build probe-length histograms/counters so hash quality
   is verified rather than assumed) before considering dynamic resizing.
2. **Bound probing.** Add explicit probe limits to insertion and erase paths (current
   linear probing has no bound besides finding an empty slot).
3. **Duplicate order references.** Handle duplicate references arising from cumulative
   order executions, cumulative order modifications, broken trade messages, and
   transport-layer retransmissions.
4. **Compile-time invariants.** Add `static_assert`s in configuration headers for
   assumptions about array sizes, masks, queue sizes, and hash/index geometry.
5. **Written design assumptions.** Keep the design assumptions documented so edge cases
   (e.g. fixed price window, 16-bit locates, trusted inputs) are explicit; see
   [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
