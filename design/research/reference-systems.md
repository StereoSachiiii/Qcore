# Reference systems and adopted lessons

This note records which production libraries and open-source trading systems shaped QuantCore and which trade-offs QuantCore rejected. Architecture decisions are recorded in [architecture.md](../architecture.md#architectural-decisions-and-rejected-alternatives).

| System | What it does well | Lesson adopted or rejected |
| --- | --- | --- |
| [NautilusTrader](https://nautilustrader.io/) | Library core with separate backtest and live engines, event bus, clock abstraction, Parquet catalog, identical strategy code in both engines. | Adopt the engine split, shared strategy source, single clock contract, and mandatory crash-restart reconciliation drills. |
| [HftBacktest](https://github.com/nkaz001/hftbacktest) | Explicit feed and order latency, exact L3 FIFO queue model, risk-adverse and probabilistic queue models, decoupled connectors. | Adopt dual-latency simulation and the three queue models. Its live connectors target crypto venues, so QuantCore keeps native US equity codecs. |
| [rigtorp SPSCQueue, HashMap, SeqLock](https://github.com/rigtorp) | Cache-line padded SPSC ring with cached indices, tight memory ordering, open-addressed hash map tuned for delete-heavy workloads. | Adopt the ring layout, cached indices, acquire and release ordering, and wait-free snapshot publication. |
| [Meta Folly](https://github.com/facebook/folly) and [Abseil](https://abseil.io/) | Power-of-two SPSC queues, flat hash maps, cache-friendly B-trees. | Reject dynamic rehashing in the hot path. Use fixed-capacity preallocated tables that fail at a configured load limit. |
| Databento DBN, QuantLib, and of_adapters | Standard MBO records, pricing isolated from execution, strict split between transport framing, payload decode, book state, and recovery. | Adopt the four-way protocol split. Add a DBN replay adapter. Keep pricing outside the hot execution path. |
| OnixS FIX Dictionary, QuickFIX, FIX SBE | Documented tag-value FIX semantics and zero-copy SBE flyweights with schema-configured endianness and repeating groups. | Keep native ITCH and OUCH on the hot path. Add an SBE adapter for CME, B3, MEMX, and Binance SBE. Confine ASCII FIX to cold adapters. |
| AMD Solarflare ef_vi, OpenOnload, Linux AF_XDP | Per-thread VNICs, hardware timestamps, CTPIO on X3 and X4, zero-copy UMEM rings over eBPF XSKMAP redirects. | Define `PacketTransportConcept` with AF_XDP as the open-source path and ef_vi as an optional build target. Run OUCH over TCP drivers. |
| [Quill](https://github.com/odygrd/quill) and [HdrHistogram](https://github.com/HdrHistogram/HdrHistogram) | Deferred binary logging through per-thread SPSC rings and logarithmic histograms with Coordinated Omission correction. | Replace hot-path console output and the fixed-bucket legacy histogram. |
| Open-source C++ HFT projects such as Kalshi_Cpp and priyanshscpp | Clean message, risk, execution, and market-data boundaries, and CI allocation interposers. | Adopt the allocation gate and layered boundaries. Reject WebSocket, JSON, and condition-variable pipelines on the sub-microsecond path. Reject dynamic `.so` strategy plugins because indirect calls block inlining. |

## What was rejected

- Node-based trees and sparse pointer tables for price levels.
- Mutex-based or sequence-consistent cross-core queues on the trading path.
- Dynamic hash map resizing during market data bursts.
- ASCII FIX parsing on the hot path.
- A single executable that links network kernel headers into every unit test.
- Benchmark claims without recorded byte order, workload scope, overflow counts, or Coordinated Omission correction.
