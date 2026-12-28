# QuantCore v2.0 Folder Structure

This layout implements the **Library-First (`libqcore`) + Thin Engine Add-Ons** architecture defined in the QuantCore v2.0 SRS/SDD, while preserving the legacy `src/`, `tests/`, and `benchmarks/` directories during phased migration.

```text
backtesting_engine/
├── libs/
│   └── qcore/                          # Reusable C++23 core library suite (libqcore)
│       ├── core/                       # Shared domain types & C++23 concepts (Clock/OrderGateway/StrategyConcept)
│       │   └── include/qcore/
│       ├── primitives/                 # Layer 0 (qcore::primitives): SPSCQueue, FlatOrderMap, SlabPool, SeqLock
│       │   ├── include/qcore/primitives/
│       │   └── src/                    # Cold-path hugepage & core-affinity helpers
│       ├── codecs/                     # Layer 1 (qcore::codecs): ITCH 5.0, OUCH 5.0, MoldUDP64, SoupBinTCP, SBE
│       │   ├── include/qcore/codecs/
│       │   └── src/                    # Session FSMs (SoupBinTcpSession)
│       ├── book/                       # Layer 2 (qcore::book): FlatLadder OrderBook, OrderBookShard, InstrumentRegistry
│       │   ├── include/qcore/book/
│       │   └── src/
│       ├── signals/                    # Layer 2 (qcore::signals): Multi-level CKS OFI, microprice, imbalance, EWMA
│       │   └── include/qcore/signals/
│       ├── accounting/                 # Layer 2 (qcore::accounting): Exact __int128 PortfolioLedger & PositionRecord
│       │   ├── include/qcore/accounting/
│       │   └── src/
│       ├── oms_risk/                   # Layer 2 (qcore::oms_risk): OrderManager FSM, PreTradeRiskGate, TokenBucket, Kill Switch
│       │   ├── include/qcore/oms_risk/
│       │   └── src/
│       ├── telemetry/                  # Cold Path (qcore::telemetry): Quill SPSC deferred logger & HdrHistogram
│       │   ├── include/qcore/telemetry/
│       │   └── src/
│       ├── sim/                        # Layer 3 (qcore::sim): SimulatedExchange, L3 FIFO / RiskAdverse / ProbQueue models
│       │   ├── include/qcore/sim/
│       │   └── src/
│       └── transports/                 # Layer 3: Pluggable PacketTransport implementations
│           ├── shm/                    # qcore::transport_shm (POSIX SHM v2 DMA ring)
│           │   ├── include/qcore/transport/shm/
│           │   └── src/
│           ├── afxdp/                  # qcore::transport_afxdp (Linux AF_XDP + eBPF XSKMAP redirect)
│           │   ├── include/qcore/transport/afxdp/
│           │   ├── src/
│           │   └── bpf/                # Bundled *.bpf.c XSKMAP redirect program
│           └── efvi/                   # qcore::transport_efvi (Optional Solarflare ef_vi / CTPIO)
│               ├── include/qcore/transport/efvi/
│               └── src/
├── apps/                               # Layer 4: Thin zero-overhead runtime engine add-ons
│   ├── qengine-backtest/src/           # Deterministic L3 backtesting executable
│   ├── qengine-live/src/               # Live kernel-bypass / paper trading executable
│   └── qsim-exchange/src/              # Out-of-process exchange simulator & ITCH 5.0 replay feeder
├── tests/
│   ├── unit/                           # Per-module unit & property tests (CTest)
│   │   ├── primitives/
│   │   ├── codecs/
│   │   ├── book/
│   │   ├── signals/
│   │   ├── accounting/
│   │   ├── oms_risk/
│   │   ├── sim/
│   │   └── telemetry/
│   ├── integration/                    # Backtest-vs-live parity, SHM v2 backpressure, SIGKILL restart drills
│   ├── alloc_gate/                     # Global operator new / malloc zero-allocation CI gate
│   └── fixtures/                       # Golden big-endian ITCH 5.0 / OUCH 5.0 / MoldUDP64 / SoupBinTCP vectors
├── fuzz/                               # libFuzzer targets (fuzz_itch5, fuzz_ouch5, fuzz_moldudp64, fuzz_soupbintcp)
│   └── corpus/                         # Seed packet corpus
├── benchmarks/
│   └── qcore/                          # HdrHistogram + Coordinated Omission + Linux perf benchmarks
├── cmake/                              # Modular CMake helpers (CompilerOptions, Sanitizers, PGO, AllocGate)
└── docs/
    └── specs/                          # QuantCore v2.0 SRS, SDD, ADRs, and architecture docs
```

## Acyclic Dependency Rules

1. **Layer 0 (`qcore::primitives`, `qcore::core`)**: Pure ISO C++23 STL only (cross-platform: Linux, macOS, Windows).
2. **Layer 1 (`qcore::codecs`)**: Depends only on Layer 0.
3. **Layer 2 (`qcore::book`, `qcore::signals`, `qcore::accounting`, `qcore::oms_risk`)**: Pure ISO C++23; zero POSIX/Linux/kernel-bypass headers.
4. **Cold Path (`qcore::telemetry`)**: Depends on Layer 0 + Quill; offloads formatting and I/O off the hot core.
5. **Layer 3 (`qcore::sim`, `qcore::transport_*`)**: Platform-gated transports (`AF_XDP`, `ef_vi`) are strictly optional CMake targets.
6. **Layer 4 (`apps/*`)**: Thin composition executables binding concrete policies to `libqcore` via C++23 concepts.
