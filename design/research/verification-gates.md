# Verification gates

These gates implement the non-functional requirements in [requirements.md](../requirements.md). The phase "Done when" lists in [migration.md](../migration.md) reference them.

1. **Unit and property suite.** Run through CTest in Debug with ASAN and UBSAN. Cover every ITCH 5.0 type, every OUCH 5.0 inbound and outbound layout, SoupBinTCP framing and recovery, order book crossed-book and FIFO invariants from $0.0001 to $199,999.99, multi-level OFI edge cases, `__int128` ledger additions, partial closes and reversals, `PreTradeRiskGate` and token bucket behavior, and all three queue models.

2. **Concurrency stress.** Run under ThreadSanitizer with 100,000,000-item pinned-core `SPSCQueue` transfers, continuous `SeqLock` updates under four concurrent readers that detect torn reads, and `SharedDmaTransport` wrap-around with a stalled consumer to prove `fill_ring` backpressure. Require zero race reports.

3. **Continuous protocol fuzzing.** Run `fuzz_itch5`, `fuzz_ouch5`, `fuzz_moldudp64`, and `fuzz_soupbintcp` with big-endian seed packets. Each release runs at least 10,000,000 inputs per target under ASAN and UBSAN with zero crashes, out-of-bounds reads, or undefined behavior reports.

4. **Allocation gate.** Build with `QCORE_ENABLE_ALLOC_GATE=ON`. Interpose global `operator new` and `malloc` around 10,000,000 post-warmup hot-path messages. Fail on any allocation.

5. **PMU and tail-latency gate.** Replay real big-endian ITCH 5.0 streams with the opening R directory messages across 104 and 500 symbols. Record calibrated `__rdtscp` latency into `HdrHistogram` with Coordinated Omission correction under nominal inter-arrival pacing. Run `perf stat -e cycles,instructions,branches,branch-misses,LLC-loads,LLC-load-misses,dTLB-loads,dTLB-load-misses` on isolated Core 1 and require IPC at least 1.5 and dTLB load misses at most 0.05 percent. Capture `perf record -F 999 -g` flame graphs and `perf annotate` disassembly on any p99 regression above 5 percent.

6. **Crash-restart reconciliation drill.** Start `qengine-live` against `qsim-exchange`, build resting orders and partial fills, kill the live process with SIGKILL, restart it, and replay the journal plus SoupBinTCP sequence recovery. Assert 100 percent parity between local `OrderManager` and `PortfolioLedger` state and exchange state. If parity cannot be established, the engine must remain in `CANCEL_ONLY` and raise an alert.
