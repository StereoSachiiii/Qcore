# QuantCore

QuantCore is the library-first replacement for the legacy `hft-engine` in this repository. It provides `libqcore`, a reusable C++23 trading library, and three thin executables: `qengine-backtest`, `qengine-live`, and `qsim-exchange`.

The repository is in migration. Design documents and folder scaffolds exist. The legacy engine under `src/` still builds while the QuantCore targets are implemented.

## Start here

| Document | Contents |
| --- | --- |
| [design/migration.md](design/migration.md) | Endstate, operator contract, build defaults, cutover map, phase checklists, and finish checklist |
| [design/architecture.md](design/architecture.md) | Shared execution pipeline, core and state , failure rules, and ideas |
| [design/reference.md](design/reference.md) | Target layout, dependency layers, concepts, cache layouts, wire formats, and SLO budgets |
| [design/requirements.md](design/requirements.md) | External interfaces, functional requirements, non-functional requirements, and open items |


## Architecture

`libqcore` layers separate pure ISO C++23 trading logic from Linux kernel-bypass transports:

- Layer 0: `qcore::core` domain types and concepts, `qcore::primitives` queues, maps, pools, and locks.
- Layer 1: `qcore::codecs` for ITCH 5.0, OUCH 5.0, MoldUDP64, SoupBinTCP, and SBE.
- Layer 2: `qcore::book`, `qcore::signals`, `qcore::accounting`, and `qcore::oms_risk`.
- Layer 3: `qcore::sim` and platform-gated transports for SHM, TCP, AF_XDP, and ef_vi.
- Layer 4: `qengine-backtest`, `qengine-live`, and `qsim-exchange`.

`qengine-backtest` and `qengine-live` use the same `TradingPipeline`, strategy, risk gate, order manager, and ledger. Only the clock, transport, order gateway, and queue model change.

## Legacy

The legacy `hft-engine` is a single-threaded NASDAQ ITCH 5.0 feed handler with a reference market maker, `VirtualMatcher` fill simulator, and separate SHM and AF_XDP ingestion paths. It builds with `QCORE_BUILD_LEGACY=ON`, which is the current default.

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

./build/hft_engine --shm -c 1
./build/market_feeder --file path/to/feed.itch --shm -c 2 --rate 100000 --count 1000000
```

Legacy build details, caveats, and source references are in [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md), [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), and [docs/COMPONENTS.md](docs/COMPONENTS.md). Those documents move to `docs/archive/` when Phase 4 removes `src/` and the legacy targets.
