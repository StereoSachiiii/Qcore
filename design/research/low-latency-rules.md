# Low-latency engineering rules

This note maps the reference material that shaped QuantCore to the rules the code and CI enforce. Implementation detail lives in [architecture.md](../architecture.md) and [reference.md](../reference.md).

| Source | Mechanism | Rule applied |
| --- | --- | --- |
| Agner Fog, *Optimizing Software in C++* and *Microarchitecture* | Sequential access enables prefetch. Power-of-two strides cause cache-set contention. Floating-point division costs 20 to 45 cycles. Constant integer division and modulo can be removed by unrolling. | Use contiguous sorted price ladders. Avoid power-of-two strides across per-book slabs. Replace hot-path division with bit shifts or precomputed reciprocals in fixed-point code. |
| Martin Thompson, LMAX Disruptor, Mechanical Sympathy | False sharing on shared cache lines causes MESI ping-pong. The Single-Writer Principle removes CAS contention. | One pinned mutating thread per book, OMS, and risk shard. Place producer and consumer indices on separate 64-byte lines with buffer padding. |
| Brendan Gregg, *Systems Performance* | USE and TSA workflows use IPC, PMU counters, and flame graphs to locate memory and branch stalls. | Release gates run `perf stat` for IPC, LLC misses, dTLB misses, and branch misses. Capture flame graphs and annotations on regressions. |
| Matt Godbolt, LLVM-MCA, C++ Core Guidelines | Compilers can defeat unverified micro-optimizations. Type-punning casts cause undefined behavior. C++23 `std::start_lifetime_as` starts object lifetime in raw storage. | Inspect hot codec and book assembly. Use `memcpy` plus byte swaps or `std::start_lifetime_as`. Ban undefined-behavior pointer punning. |
| Carl Cook, CppCon 2017, and David Gross, CppCon 2024 | Hot and cold path separation, idle cache warming, no virtual dispatch, sorted flat vectors instead of node trees. | Use best-at-back flat ladders, idle cache warming, no virtual calls on the hot path, and sorted contiguous containers. |
| Timur Doumler and Charles Frasch | Tail latency matters more than average throughput. SeqLock publishes snapshots without blocking writers. Cached SPSC indices avoid atomic loads. CI allocation gates stop regressions. | Publish risk limits through `SeqLock`. Use cached-index SPSC queues. Fail CI when a hot-path test allocates. Disable FMA contraction for reproducible quant math. |
| Anthony Williams, *C++ Concurrency in Action* | Explicit happens-before edges come from acquire and release operations. Relaxed ordering avoids unnecessary fences. `volatile` is not a cross-thread synchronization tool. | Document ordering on every atomic in `qcore::primitives`. Ban `volatile` for cross-thread flags. Replace the legacy shutdown flag. |
| Donadio, Ghosh, Rossier, *Developing HFT Systems*, and Mei Wong, *Building a Working HFT System in C++ with Coding Agents* | Separate critical trading threads from logging, console, and disk work. Use a realistic exchange simulator, pre-trade risk gate, and kill switch. | Keep formatting and I/O off the hot core. Ship `qsim-exchange`, synchronous `PreTradeRiskGate`, and an out-of-band kill switch. |

## Rules checked in CI

1. No heap allocation on the hot path. Enforced by the allocation gate.
2. No mutex, condition variable, blocking syscall, `std::cout`, or formatted I/O on the hot path.
3. No runtime virtual dispatch or RTTI in core targets.
4. No mutable process-global statics in core libraries.
5. No Linux, POSIX, libbpf, or libxdp headers in Layer 0 through Layer 2 targets.
6. No optimization flags in Debug builds.
7. Every latency report includes overflow counts and at least three runs.
