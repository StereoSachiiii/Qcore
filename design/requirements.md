# QuantCore requirements

These requirements define the QuantCore endstate. Evidence and rationale are in [research/README.md](research/README.md). Where research notes conflict with [architecture.md](architecture.md) or [reference.md](reference.md), the design documents win.

## Scope and constraints

QuantCore replaces `hft-engine` with `libqcore` and three executables: `qengine-backtest`, `qengine-live`, and `qsim-exchange`. It covers NASDAQ TotalView-ITCH 5.0 market data, NASDAQ OUCH 5.0 order entry over SoupBinTCP 4.1, exact fixed-point accounting, synchronous pre-trade risk checks, deterministic Level-3 backtesting, and Linux kernel-bypass live trading. Distributed multi-host orchestration, browser interfaces, regulatory warehouses, and clearing integration are outside scope.

Live deployment targets Linux x86_64 with GCC 14 or later or Clang 18 or later, C++23, isolated physical cores, SMT disabled, the performance CPU governor, 2 MiB or 1 GiB hugepages, and raised `RLIMIT_MEMLOCK`. Portable libraries and `qengine-backtest` build on Linux x86_64, Linux ARM64, macOS, and Windows.

Hot-path code shall not call `malloc` or `new`, block on syscalls, take mutexes or condition variables, format console output, dispatch through virtual functions, enable RTTI, or throw exceptions. Core library targets build with `-fno-rtti` and `-fno-exceptions`.

Prices use signed 64-bit integer ticks with explicit venue tick scaling. ITCH and OUCH Price(4) values use 10,000 ticks per dollar. Each `OrderBookShard` covers one venue order-reference namespace.

## External interfaces

| ID | Interface | Contract |
| --- | --- | --- |
| EIF-01 | Kernel-bypass market data ingress | Consumes Ethernet frames through AF_XDP with a bundled XSKMAP redirect program or through Solarflare ef_vi. Strips 802.1Q VLAN tags, IPv4 headers with variable IHL, UDP headers, and 20-byte MoldUDP64 headers carrying 2-byte big-endian length-prefixed ITCH 5.0 messages. |
| EIF-02 | Historical and IPC replay ingress | Reads SoupBinTCP 4.1 or 2-byte big-endian length-prefixed ITCH 5.0 captures, DBN market-by-order replay records through an adapter, and versioned POSIX shared-memory rings with ABI magic and version headers and forced `fill_ring` frame recycling. |
| EIF-03 | Exchange order entry egress | Encodes big-endian OUCH 5.0 messages inside SoupBinTCP 4.1 Unsequenced Data packets over TCP. Decodes SoupBinTCP Sequenced Data packets carrying OUCH 5.0 execution reports, login responses, and heartbeats. TCP drivers include kernel sockets, OpenOnload or TCPDirect, and the SHM or loopback simulator. |
| EIF-04 | Venue protocol adapters | Provides a zero-copy FIX SBE flyweight contract and a cold-path tag-value FIX adapter. Binary hot-path codecs handle ITCH, OUCH, MoldUDP64, and SoupBinTCP. |
| EIF-05 | Control and telemetry | Serves a Unix domain socket JSON line protocol for kill switch, symbol enable or disable, risk limit updates through `SeqLock`, state queries, and graceful drain. Writes structured logs, journals, and HdrHistogram reports to cold-path sinks. |

## Functional requirements

| ID | Priority | Target | Requirement |
| --- | --- | --- | --- |
| FR-001 | P0 | `qcore::primitives` | `SPSCQueue<T>` shall implement a bounded wait-free power-of-two ring with `alignas(64)` separation of `write_idx_`, `read_idx_cache_`, `read_idx_`, and `write_idx_cache_`, `kPadding` guards, batch operations, and relaxed, acquire, and release ordering. |
| FR-002 | P0 | `qcore::primitives` | `FlatOrderMap` shall implement a fixed-capacity preallocated open-addressing map with SplitMix64 hashing, backward-shift deletion, a configurable maximum load of 70 percent by default, duplicate-key rejection, bounded probe length, and `UINT64_MAX` as the empty sentinel so key 0 is valid. |
| FR-003 | P0 | `qcore::primitives` | `SlabPool<T>` shall preallocate 64-byte-aligned slots using `alignas(T) std::byte` storage, support optional 2 MiB and 1 GiB hugepages with allocation status, and provide O(1) `allocate()` and `deallocate()`. |
| FR-004 | P1 | `qcore::primitives` | `SeqLock<T>` shall publish trivially copyable snapshots from one writer to multiple readers without blocking the writer. |
| FR-005 | P0 | `qcore::codecs` | `Itch5Decoder` shall check buffer length against the exact ITCH 5.0 message length before reading fields. It shall decode big-endian S (12 B), R (39 B), H (25 B), A (36 B), F (40 B), E (31 B), C (36 B), X (23 B), D (19 B), U (35 B), P (44 B), Q (40 B), and B (19 B) with instance-local locate masks. |
| FR-006 | P0 | `qcore::codecs` | `Itch5Decoder` shall decode H trading states H, P, Q, and T, populate C `execution_price` and `printable`, and leave unpopulated price fields zero on E so prior-message values cannot leak. |
| FR-007 | P0 | `qcore::codecs` | `Ouch5Codec` shall encode big-endian OUCH 5.0 inbound messages O (47 B plus TLV), U (40 B plus TLV), and X (9 B or 11 B plus TLV) with strictly increasing day-unique `UserRefNum` per channel, and shall decode outbound A, U, C, E, J, and P messages. |
| FR-008 | P1 | `qcore::codecs` | `MoldUdp64Framer` and `SoupBinTcpSession` shall unwrap multi-message datagrams, detect sequence gaps, encode re-request packets, and manage SoupBinTCP 4.1 login, heartbeats, sequenced and unsequenced packets, and reconnect recovery. |
| FR-009 | P0 | `qcore::book` | `OrderBook` shall store prices as signed 64-bit ticks without a fixed price window and shall cover the ITCH domain from $0.0001 to $200,000.0000 without unsigned underflow. |
| FR-010 | P0 | `qcore::book` | `OrderBookShard` shall maintain exact FIFO queues per price level, O(1) order lookup through a shard-shared `FlatOrderMap`, O(1) best bid and ask access, share deduction and volume increment on E and C, remove orders at zero shares, apply U replace semantics, and track H halt state. |
| FR-011 | P0 | `qcore::book` | `InstrumentRegistry` shall keep per-instance symbol and locate tables populated from R messages, enforce per-instance symbol whitelists without process-global statics, and expose trading status. |
| FR-012 | P0 | `qcore::signals` | `OfiSignalEngine` shall compute multi-level Cont-Kukanov-Stoikov OFI on price and quantity changes across levels 1 through K, including level disappearance, plus microprice, imbalance, and EWMA z-scores without division by zero or allocation. |
| FR-013 | P0 | `qcore::oms_risk` | `OrderManager` shall enforce the states Created, PendingNew, Live, PartiallyFilled, PendingReplace, PendingCancel, Filled, Canceled, and Rejected. It shall reserve pending exposure separately from confirmed fills, reconcile outbound A, E, C, U, and J reports, and allocate day-unique `UserRefNum` values. |
| FR-014 | P0 | `qcore::oms_risk` | `PreTradeRiskGate` shall validate each order synchronously before wire encoding against kill switch and halt state, maximum order quantity, 128-bit notional limit, projected worst-case position, best-quote fat-finger collar, self-trade prevention, and a fixed-point token-bucket rate limit driven by the pipeline clock. |
| FR-015 | P0 | `qcore::oms_risk` | `PreTradeRiskGate` shall fail closed. An uncalibrated quote, halted symbol, stale feed, audit backpressure, or breached daily loss limit shall move the shard into `CANCEL_ONLY` or `KILL_SWITCH_TRIPPED` and cause `OrderManager` to emit cancel-all orders. |
| FR-016 | P1 | `qcore::oms_risk` | `OrderManager` shall publish non-blocking order and fill records to a cold-path append-only journal and shall reconcile local state against exchange open orders and drop-copy streams at startup. |
| FR-017 | P0 | `qcore::accounting` | `PortfolioLedger` shall track per-symbol `net_qty` as `int64_t`, cost basis as `__int128`, and realized PnL as `__int128`, handling additions, partial closes, full closes, and sign-flipping reversals in exact integer arithmetic. |
| FR-018 | P0 | `qcore::accounting` | `PortfolioLedger` shall update portfolio realized and mark-to-market unrealized PnL incrementally in O(1) without heap allocation or mutation during read queries. |
| FR-019 | P0 | `qcore::sim` | `SimulatedExchange` shall run a deterministic single-threaded Level-3 matching loop with configurable feed and order latency, fee and rebate accounting, and pluggable queue models. |
| FR-020 | P0 | `qcore::sim` | `qcore::sim` shall provide `L3FifoQueueModel`, `RiskAdverseQueueModel`, and `ProbQueueModel` with the priority, trade attribution, and cancellation attribution rules documented in [architecture.md](architecture.md). |
| FR-021 | P0 | `qcore::transport_shm` | `SharedDmaTransport` shall validate ABI magic and version headers, synchronize readiness with atomics, enforce `fill_ring` backpressure without overwriting unread frames, and honor an atomic stop flag. |
| FR-022 | P1 | `qcore::transport_afxdp` | `AfXdpTransport` shall provide Linux AF_XDP RX and TX with a bundled eBPF XSKMAP redirect program, explicit UMEM frame ownership, `XDP_USE_NEED_WAKEUP` kicks, and TX completion reclamation. |
| FR-023 | P2 | `qcore::transport_efvi` | `EfViTransport` shall provide an optional compile-time `PacketTransportConcept` implementation over Solarflare ef_vi RX and CTPIO TX. |
| FR-024 | P0 | `qengine-backtest` | `qengine-backtest` shall instantiate any `StrategyConcept` type over `libqcore`, `SimulatedExchange`, and ITCH replay, run in simulated time, and emit a JSON analytics report. |
| FR-025 | P0 | `qengine-live` | `qengine-live` shall instantiate the same `StrategyConcept` type over the shared `TradingPipeline`, selected live transport, and OUCH over SoupBinTCP gateway with memory locking, stack prefaulting, core pinning, and signal-safe shutdown. |
| FR-026 | P0 | `qcore::telemetry` | `qcore::telemetry` shall provide deferred binary logging through a per-thread SPSC ring and backend thread, plus a logarithmic HdrHistogram with Coordinated Omission correction and per-stage TSC markers. |
| FR-027 | P0 | Build system | The build shall keep `-O3`, `-flto`, and `-march=native` off Debug, register all tests in CTest, enforce `-fno-rtti` and `-fno-exceptions` on core targets, support two-stage PGO, and support `QCORE_ENABLE_ALLOC_GATE=ON`. |
| FR-028 | P1 | `qsim-exchange` | `qsim-exchange` shall provide an out-of-process matching simulator and big-endian ITCH 5.0 replay feeder that emits R directory messages before order events and accepts OUCH 5.0 over SoupBinTCP. |

## Non-functional requirements

| ID | Requirement |
| --- | --- |
| NFR-001 | Core in-process latency on 104-symbol ITCH replay: p50 at most 80 ns, p99 at most 250 ns, p99.99 at most 1,500 ns. |
| NFR-002 | Software tick-to-wire latency through strategy, risk gate, OMS, and 47-byte OUCH encoding: p50 at most 250 ns, p99 at most 750 ns, p99.99 at most 3,000 ns. |
| NFR-003 | Single isolated core throughput: at least 5,000,000 valid ITCH messages per second sustained and 12,000,000 per second burst across 104 books with zero RX ring drops. |
| NFR-004 | Zero calls to `malloc`, `calloc`, `realloc`, `free`, `operator new`, or `operator delete` across 10,000,000 post-warmup hot-path messages under the allocation gate. |
| NFR-005 | Core domain memory at most 32 MiB for 104 symbols and 200,000 live orders, and at most 64 MiB for 500 symbols and 500,000 live orders. |
| NFR-006 | Deferred log emission at most 25 ns p50 and 80 ns p99 with no formatting or disk I/O on the hot core. |
| NFR-007 | Repeated backtests on identical input produce identical order streams and `__int128` PnL, with `-ffp-contract=off` and denormal handling fixed in the build. |
| NFR-008 | All Layer 1 decoders survive at least 10,000,000 libFuzzer inputs under ASAN and UBSAN with zero crashes, out-of-bounds reads, or undefined behavior reports. |
| NFR-009 | The kill switch stops new order creation within 10 microseconds and enqueues cancel-all orders within 100 microseconds. |
| NFR-010 | Core libraries have zero mutable process-global statics, and one process can run at least eight isolated backtest instances. |
| NFR-011 | On 104-symbol ITCH replay with 2 MiB hugepages, IPC is at least 1.5, branch miss rate is at most 1.5 percent, and dTLB load misses are at most 0.05 percent of loads. |
| NFR-012 | A strategy in `qengine-backtest` and `qengine-live` against `qsim-exchange` with the same stream and matched latency makes identical order decisions and reconciles PnL within modeled jitter. |
| NFR-013 | GCC 14 and later and Clang 18 and later build with zero warnings under `-Wall -Wextra -Wpedantic -Wconversion -Werror`. Debug keeps assertions and debugger symbols. |
| NFR-014 | `ctest --output-on-failure` passes 100 percent of unit, property, fuzz-regression, and integration targets with zero disabled or known-failing tests. |
| NFR-015 | Every latency benchmark reports minimum, p50, p90, p99, p99.9, p99.99, maximum, sample count, zero overflow count, and Coordinated-Omission-corrected quantiles from HdrHistogram over at least three trials. |

## Open protocol items

| ID | Item | Owner | Blocks |
| --- | --- | --- | --- |
| OPI-01 | Verify the trailing fields and total length of the OUCH 5.0 outbound `U` Order Replaced message beyond offset 38 against the official Nasdaq OUCH 5.0 specification. | Phase 2 `qcore::codecs` work | FR-007, Phase 2 exit |
