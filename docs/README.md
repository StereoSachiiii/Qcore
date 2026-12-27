# hft-engine Documentation

`hft-engine` is a C++23, low-latency market-data and simulated trading engine built around
NASDAQ ITCH 5.0 messages. It preallocates its hot-path memory, keeps the order book in a
cache-oriented layout, and includes two ingestion paths:

- a zero-copy **shared-memory DMA ring** used for local engine/feeder runs, and
- a **Linux AF_XDP** socket path for NIC-level packet ingestion.

> **Name note:** the repository directory is named `backtesting_engine`, but the code is an
> HFT feed handler and simulated market-making engine, not a historical backtester. Fill
> simulation happens online from live/replayed ITCH messages.

## Documentation Map

| Document | What it covers |
| :--- | :--- |
| [ARCHITECTURE.md](ARCHITECTURE.md) | End-to-end data flow, ingestion modes, order book internals, memory layout, strategy/execution model, concurrency, assumptions, and limitations |
| [COMPONENTS.md](COMPONENTS.md) | Module-by-module reference for every source directory, plus extension points |
| [BUILD_AND_RUN.md](BUILD_AND_RUN.md) | Prerequisites, CMake targets/presets, build and tuning scripts, CLI reference, operating modes, and troubleshooting |
| [BENCHMARKS_AND_TESTS.md](BENCHMARKS_AND_TESTS.md) | Test and benchmark inventory, how to run them, historical results, and measurement caveats |

## Project at a Glance

```text
ITCH 5.0 input
  ├─ historical/replay file ──► market_feeder ──► shared-memory DMA ring ──► hft_engine
  ├─ synthetic packets      ──► market_feeder ──► shared-memory DMA ring ──► hft_engine
  └─ NIC packets            ───────────────────► AF_XDP socket ──────────► hft_engine

hft_engine hot path
  raw frame ─► ITCHParser::parse ─► Strategy::on_event
            ─► OrderBookManager::process_order ─► OrderBook mutation
            ─► Strategy::on_order_book_update ─► Strategy::on_trade
```

Core building blocks:

- **`ITCHParser`** — parses a hot subset of NASDAQ ITCH 5.0 messages using direct
  big-endian loads and a stock-locate interest mask.
- **`OrderBook`** — per-symbol book with a fixed price window, `PriceLevel` FIFO queues,
  a four-level hierarchical bitset for O(1) best bid/ask, and an open-addressed order
  reference index.
- **`OrderBookManager`** — lazily creates up to 65,536 per-locate books, handles symbol
  directory (`R`) whitelisting, and dispatches messages through a 256-entry function table.
- **`SharedDmaChannel` / `LinuxAfXdpSocket`** — zero-copy ingestion transports. The shared
  memory path emulates DMA rings between processes; the AF_XDP path binds a Linux XSK socket
  backed by hugepage UMEM.
- **`SimpleMarketMaker` + `VirtualMatcher`** — a reference market-making strategy with
  OFI/microprice/imbalance signals and simulated queue-position fills, tracked by
  `PositionManager` and `PnLTracker`.
- **`ZeroCopyOrderTransmitter`, `OuchOrderTemplate`, `FastRiskChecker`** — an OUCH 5.0
  order-formatting, pre-trade risk, and zero-copy TX path exercised by benchmarks.
- **`metrics::TscClock` / `LatencyHistogram`** — calibrated TSC timing and preallocated
  latency histograms used by the benchmark harness.

## Current Scope and Important Caveats

- The production target is **Linux x86_64** (GCC/Clang + CMake + Ninja recommended). The
  network and feeder code uses POSIX shared memory and sockets; Windows support is partial
  and the full engine/feeder does not compile as-is on Windows.
- The main `hft_engine` executable runs the reference strategy against simulated fills.
  The OUCH order transmitter is **not** wired into the main engine loop; it is currently
  used by the zero-copy/tick-to-wire benchmark components.
- `SimpleMarketMaker` only activates a symbol after a Stock Directory (`R`) message
  matches its configured list. The synthetic feeder emits only Add Orders (`A`) for
  locate `1` with no `R` messages, so the main engine's whitelist (which clears the
  parser interest mask) drops that synthetic stream. Use a length-prefixed ITCH file
  containing `R` messages for a meaningful replay.
- Input is trusted market-data bytes: the parsers assume valid ITCH message lengths and
  do not perform defensive bounds checking on every field.
- Benchmark numbers in `BENCHMARK_LOGS.md` / `benchmarks/OPTIMIZATIONS.md` (and older
  README snippets) are historical snapshots with different workloads and some stale
  figures. `strategy_test` also has a known pre-existing assertion failure. See
  [BENCHMARKS_AND_TESTS.md](BENCHMARKS_AND_TESTS.md).
- There is no CTest integration; tests are standalone executables and use `assert`, so
  build them without `NDEBUG` (e.g. `-DCMAKE_BUILD_TYPE=Debug`) to keep checks active.
- See [ARCHITECTURE.md](ARCHITECTURE.md#11-known-limitations-and-caveats) for the detailed
  list of design assumptions and current gaps.

## Quick Commands

```bash
# Configure and build all CMake targets (Linux)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

# Build + apply low-latency tuning + build with PGO-use flags
./scripts/build_and_tune.sh

# Run the three benchmarks used by the script (full system, tick-to-trade, full tick-to-wire)
./scripts/build_and_run.sh benchmark

# Engine + synthetic feeder over shared memory (see synthetic/whitelist caveat above;
# start the engine first and prefer `market_feeder --file` with `R` messages for replay)
./scripts/build_and_run.sh shm --count 1000000

# Engine on an AF_XDP NIC interface
./scripts/build_and_run.sh af_xdp eth0
```

Note that `build_and_run.sh shm` also relies on a fixed 300 ms delay instead of waiting
for the engine's ready output, so a slow engine startup can race with segment creation.
Starting `./build/hft_engine --shm -c <core>` manually, waiting for its readiness message,
and then launching `./build/market_feeder --file <path> --shm -c <feeder-core>` is more
reliable.

For flags, test details, and platform notes, continue with
[BUILD_AND_RUN.md](BUILD_AND_RUN.md).
