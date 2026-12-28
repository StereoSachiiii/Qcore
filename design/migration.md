# QuantCore migration

This document defines the endstate of the migration from `hft-engine` to QuantCore and the work required to reach it. Read [architecture.md](architecture.md) for design rationale, [reference.md](reference.md) for target layouts and contracts, and [requirements.md](requirements.md) for normative requirements.

## Endstate

The repository contains one library suite, three executables, and no legacy engine:

- `libqcore` contains the CMake targets listed in [reference.md](reference.md#module-dependency-layers).
- `qengine-backtest` runs deterministic Level-3 backtests over ITCH 5.0 captures and DBN replay records.
- `qengine-live` runs live or paper trading through SHM, AF_XDP, or ef_vi market data and an OUCH 5.0 over SoupBinTCP 4.1 order gateway.
- `qsim-exchange` is an out-of-process matching simulator and ITCH 5.0 replay feeder over `SharedDmaTransport`.

`qengine-backtest` and `qengine-live` instantiate the same `TradingPipeline` template with the same `PreTradeRiskGate`, `OrderManager`, `PortfolioLedger`, and `StrategyConcept`. They differ only in their `Clock`, `PacketTransport`, `OrderGateway`, and queue model policies.

## Current state and next action

At this commit the repository has the design documents, scaffold directories, and CMake interface targets for `qcore::core`, `qcore::primitives`, `qcore::codecs`, `qcore::book`, `qcore::signals`, `qcore::accounting`, `qcore::oms_risk`, and `qcore::sim`. No QuantCore headers, tests, benchmarks, or application sources exist yet. `QCORE_BUILD_LEGACY=ON` still builds the legacy engine.

The next action is the first task in Phase 1:

1. Create `libs/qcore/include/qcore/types.hpp` with `PriceTicks`, `Qty`, `Locate`, `OrderId`, `TsNs`, `Side`, `TradingState`, `OrderEvent`, and `ExecReport`.
2. Create `libs/qcore/include/qcore/concepts.hpp` with `ClockConcept`, `OrderGatewayConcept`, `BookViewConcept`, `StrategyConcept`, and `PacketTransportConcept` from [reference.md](reference.md#c23-concept-contracts).
3. Add `tests/unit/concepts_test.cpp` with minimal model types that satisfy each concept and negative tests that fail a concept check.
4. Register the test as `core_concepts_test` in CMake and run it:

```bash
cmake --preset linux-debug
cmake --build out/build/linux-debug --target core_concepts_test
ctest --test-dir out/build/linux-debug --output-on-failure -R core_concepts_test
```

After this test passes, continue Phase 1 in this order: `qcore::primitives`, ITCH and framing codecs, `qcore::book`, `qcore::signals`, `qcore::accounting`, then the Phase 1 CI gates. Each module gets its unit tests under `tests/unit/` in the same change. Do not start Phase 2 work until the Phase 1 "Done when" list passes.

### Runtime context

```text
Market data                                      Order entry

ITCH 5.0 capture ──► qengine-backtest ──► JSON report
                       │ SimClock
                       │ SimulatedExchange
                       └─ SimOrderGateway

qsim-exchange ──SHM──┐
NASDAQ multicast ────┤
or replay capture ───┼──► qengine-live ──SoupBinTCP/OUCH──► exchange or qsim-exchange
                     │        │
AF_XDP, ef_vi, SHM ──┘        ├──Unix socket──► control CLI
                              └──SPSC rings──► journal, logs, metrics
```

`qengine-live` owns its control listener on Core 0 and its backend sink on Core 2. `qsim-exchange` is a separate process on Core 3 or on another host.

### Endstate repository

```text
design/                 normative design and migration documents
examples/simple_mm.hpp  simple market maker shared by both engines
libs/qcore/             libqcore targets
apps/qengine-backtest/  deterministic backtest executable
apps/qengine-live/      live and paper trading executable
apps/qsim-exchange/     exchange simulator and replay feeder
tests/                  unit, integration, allocation-gate, and fixture tests
fuzz/                   libFuzzer codec targets and corpus
benchmarks/qcore/       HdrHistogram and perf benchmarks
cmake/                  compiler, sanitizer, PGO, and allocation-gate helpers
docs/                   user guides and archived legacy documentation
```

The following files and targets are removed before the endstate is declared:

- `src/` and the legacy `hft_core` interface library.
- `hft_engine` and `market_feeder` executables.
- `QCORE_BUILD_LEGACY`, `QCORE_BUILD_BENCHMARKS` legacy blocks, and legacy target definitions.
- `tests/*.cpp` legacy tests and `benchmarks/*.cpp` legacy benchmarks.
- `scripts/build_and_run.sh` and `scripts/build_and_tune.sh`, which call legacy targets.
- `docs/ARCHITECTURE.md`, `docs/COMPONENTS.md`, `docs/BUILD_AND_RUN.md`, and `docs/BENCHMARKS_AND_TESTS.md`, which move to `docs/archive/`.
- `BENCHMARK_LOGS.md` and `benchmarks/OPTIMIZATIONS.md`, which move to `docs/archive/`.

### Build defaults

The default configure builds portable targets on Linux, macOS, and Windows: `qcore::core`, `qcore::primitives`, `qcore::codecs`, `qcore::book`, `qcore::signals`, `qcore::accounting`, `qcore::oms_risk`, `qcore::sim`, `qcore::telemetry`, and `qengine-backtest`.

Linux builds add `qcore::transport_shm`, `qcore::transport_tcp`, `qengine-live`, and `qsim-exchange`. The following options are opt-in:

| Option | Default | Effect |
| --- | --- | --- |
| `QCORE_WITH_AFXDP` | `OFF` | Adds `qcore::transport_afxdp`, the eBPF redirect object, and the AF_XDP path in `qengine-live`. |
| `QCORE_WITH_EFVI` | `OFF` | Adds `qcore::transport_efvi` and the Solarflare CTPIO path in `qengine-live`. |
| `QCORE_ENABLE_ASAN` | `OFF` | Adds AddressSanitizer flags. |
| `QCORE_ENABLE_UBSAN` | `OFF` | Adds UndefinedBehaviorSanitizer flags. |
| `QCORE_ENABLE_TSAN` | `OFF` | Adds ThreadSanitizer flags. Cannot be combined with ASAN or UBSAN. |
| `QCORE_ENABLE_ALLOC_GATE` | `OFF` | Interposes allocation functions for hot-path tests. |
| `QCORE_ENABLE_WERROR` | `OFF` | Adds `-Werror`. CI sets this on. |
| `QCORE_PGO_GENERATE` | `OFF` | Adds profile generation flags. Mutually exclusive with `QCORE_PGO_USE`. |
| `QCORE_PGO_USE` | `OFF` | Adds profile use flags. Requires profile data from a previous generate build. |

### Operator contract

The endstate defines these external contracts:

- Configuration uses TOML files passed with `--config`. The `[engine]` table holds `mode`, `shard_core`, and `config_dir`. The `[risk]` table holds `max_order_qty`, `max_order_notional`, `max_position`, `max_price_deviation_bps`, `max_orders_per_sec`, `daily_loss_limit_ticks`, and `feed_timeout_ms`. Each `[[symbols]]` entry holds `symbol`, `locate`, `enabled`, and `strategy_params`. Each `[[shards]]` entry holds `core`, `locates`, `order_map_slots`, `order_slots`, `level_slots`, and `ladder_entries_per_book`.
- `qengine-backtest --config <file> --itch <file> --report <file>` runs a deterministic replay. `--dbn <file>` is accepted when the DBN adapter is present.
- `qengine-live --config <file> --transport <shm|afxdp|efvi> --iface <name> --queue <n> --control <socket>` runs live or paper trading. Paper mode uses `--paper` and the simulated gateway.
- `qsim-exchange --config <file> --itch <file> --shm <name>` replays or matches orders over the shared-memory transport.
- The control socket accepts one JSON object per line and returns one JSON object per line. Commands are `status`, `risk_limits`, `kill`, `symbol`, and `drain`. Responses contain `ok` and either `result` or `error`.
- The cold-path order journal is an append-only binary file with a header containing `QCJ1`, format version, and shard id. Each record contains a monotonically increasing sequence number, timestamp, event type, order fields, and CRC32. Sequence gaps stop replay.
- Startup replays the journal into tentative state, then reconciles against the venue open-order and drop-copy stream. Exchange state is authoritative. Any unresolved mismatch leaves the engine in `CANCEL_ONLY` and emits an alert.
- `qengine-backtest` writes a JSON report containing run metadata, orders, fills, fees, realized and unrealized PnL in ticks, drawdown, fill ratio, queue statistics, and HdrHistogram quantiles with sample and overflow counts.

## Cutover map

| Legacy artifact | Replacement | Phase | Removal condition |
| --- | --- | --- | --- |
| `src/core/data/itch_file_parser.hpp` | `qcore::codecs` `Itch5Decoder` and framing state machines | 1 | Golden vectors and fuzz tests pass for all ITCH 5.0 messages in scope. |
| `src/core/orderbook.hpp`, `orderbook_memory.hpp`, `hierarchical_bitset.hpp` | `qcore::book` `OrderBookShard`, `FlatLadder`, `OrderBook`, shard pools | 1 | Property tests pass and DEF-02, DEF-06, DEF-07 are closed. |
| `src/core/types/strategy_types.hpp`, `position_manager.hpp`, `pnl_tracker.hpp` | `qcore::accounting` `PortfolioLedger`, `PositionRecord` | 1 | Fixed `strategy_test` cases and property tests pass and DEF-01 is closed. |
| `src/core/queue.hpp`, `object_pool.hpp`, `order_book_manager.hpp` globals | `qcore::primitives` `SPSCQueue`, `FlatOrderMap`, `SlabPool`, `SeqLock` | 1 | TSAN stress and multi-instance isolation tests pass. |
| `src/core/execution/ouch_order_template.hpp` | `qcore::codecs` `Ouch5Codec` | 2 | Big-endian golden vectors cover inbound O, U, X and outbound A, E, C, J, P, U. |
| `src/core/risk/fast_risk_checker.hpp` | `qcore::oms_risk` `PreTradeRiskGate`, `TokenBucketLimiter`, `OrderManager` | 2 | Risk and OMS state tests pass and DEF-05 is closed. |
| `src/core/strategy/market_maker.hpp` | `examples/simple_mm.hpp` targeting `StrategyConcept` | 2 | Same header compiles into both engines and parity test passes. |
| `src/core/strategy/virtual_matcher.hpp` | `qcore::sim` `SimulatedExchange` and queue models | 2 | Queue model tests match analytical cases and repeat runs are bit-identical. |
| `src/main.cpp` | `qengine-live` and `qengine-backtest` | 2 and 3 | Commands in the operator contract run end to end. |
| `src/feeder/market_feeder.cpp` | `qsim-exchange` replay feeder | 3 | Engine accepts shared-memory replay with correct backpressure. |
| `src/core/network/af_xdp_socket.hpp`, `zero_copy_*.hpp`, `xdp_umem.hpp` | `qcore::transport_afxdp`, `qcore::transport_shm` | 3 | Loopback and NIC integration tests pass and DEF-08 is closed. |
| `src/core/metrics/latency_harness.hpp` | `qcore::telemetry` Quill backend and `HdrHistogram` | 3 | Allocation-gate and perf gates pass and DEF-10 is closed. |
| `tests/*.cpp` legacy tests | `tests/unit`, `tests/integration`, `tests/alloc_gate`, `tests/fixtures` | 1 to 4 | Coverage of closed defects is replaced by CTest targets. |
| `benchmarks/*.cpp` legacy benchmarks | `benchmarks/qcore` | 3 | Every NFR benchmark reports through `HdrHistogram` with overflow counts. |

## Phases

Keep the build warning-free and `ctest --output-on-failure` passing before starting the next phase.

## Phase 1: library foundation and bug fixes

Build `qcore::core`, `qcore::primitives`, `qcore::codecs` ITCH and framing, `qcore::book`, `qcore::signals`, and `qcore::accounting`. Resolve the open OUCH `U` layout item in [requirements.md](requirements.md#open-protocol-items). Add tests that cover DEF-01, DEF-02, DEF-03, DEF-06, DEF-07, DEF-08, and DEF-12. Add the allocation gate, libFuzzer targets for ITCH, MoldUDP64, and SoupBinTCP framing, and a test that builds two independent decoders and books in one process.

Done when:

- `ctest` passes tests for every module built in this phase.
- DEF-01, DEF-02, DEF-03, DEF-06, DEF-07, DEF-08, and DEF-12 are fixed and have regression tests.
- No core library target includes POSIX, Linux, libbpf, or libxdp headers.
- `qcore::book` does not depend on `qcore::codecs`.

## Phase 2: execution, risk, and the backtest engine

Build OUCH 5.0 in `qcore::codecs`, and `OrderManager`, `PreTradeRiskGate`, and `TokenBucketLimiter` in `qcore::oms_risk`. Build `SimulatedExchange` with the three queue models in `qcore::sim`. Build `qengine-backtest` and move `SimpleMarketMaker` into `examples/simple_mm.hpp`. Add the shared `TradingPipeline`, pass time through the clock policy, and add the journal writer and JSON report.

Done when:

- `qengine-backtest` runs an ITCH 5.0 capture with `SimpleMarketMaker` and writes a valid JSON report.
- Two runs on the same input produce the same order stream and `__int128` PnL.
- DEF-04, DEF-05, and DEF-11 are fixed and have regression tests.
- The backtest path runs through `PreTradeRiskGate`, `OrderManager`, and `PortfolioLedger`.

## Phase 3: live transports, telemetry, and parity

Build `qcore::telemetry`, `qcore::transport_shm`, `qcore::transport_tcp`, `qcore::transport_afxdp`, `qengine-live`, and `qsim-exchange`. Connect the control socket, kill switch, risk limit updates, and crash-restart reconciliation. Add the backtest-vs-live parity test and the SIGKILL restart drill.

Done when:

- DEF-08 transport items, DEF-09 items, and DEF-10 are fixed.
- `qengine-live` and `qsim-exchange` complete a paper trading run and a loopback run.
- Both engines make the same strategy decisions for the same stream and matched latency.
- The SIGKILL drill restores `OrderManager` and `PortfolioLedger` state to exchange truth, or leaves the engine in `CANCEL_ONLY` with an alert.
- The allocation gate passes on the live hot-path test.

## Phase 4: certification, optional adapters, and legacy removal

Certify the SLO budgets in [reference.md](reference.md#target-slo-budgets), enable the two-stage PGO workflow, and check hot-loop disassembly. Add optional `qcore::transport_efvi`, the DBN replay adapter, and the SBE adapter. Archive legacy documents and logs under `docs/archive/`, remove the legacy files and targets listed in [Endstate](#endstate), and add the endstate build scripts and presets.

## Finished when

The migration is complete when a clean checkout passes these checks:

1. `QCORE_BUILD_LEGACY` and `src/` are absent, and the default configure builds only QuantCore targets.
2. `ctest --output-on-failure` passes all unit, property, integration, allocation-gate, and fuzz-regression tests.
3. All twelve defects in [legacy-audit.md](research/legacy-audit.md#defect-register) have passing regression tests.
4. All NFR checks in [requirements.md](requirements.md#non-functional-requirements) and [verification-gates.md](research/verification-gates.md) pass on the reference hardware envelope.
5. `qengine-backtest` and `qengine-live` pass the parity test against `qsim-exchange`, and the SIGKILL restart drill passes.
6. The operator contracts in [Endstate](#operator-contract) work and have integration tests.
7. Root `README.md` and `docs/README.md` point only to the QuantCore documents.


