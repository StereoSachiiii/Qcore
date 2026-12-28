# Performance & Benchmark Logs

> Archived historical measurements for the legacy `hft-engine`. They are not QuantCore results. QuantCore budgets and verification methods are in [design/reference.md](design/reference.md#target-slo-budgets).

**Environment & Test System Details:**
- **CPU**: 11th Gen Intel(R) Core(TM) i5-11400H @ 2.70GHz (6 Cores / 12 Threads)
- **Caches**: L1d: 48 KiB/core, L2: 1.25 MiB/core, L3: 12 MiB shared LLC
- **Compiler**: GCC 15.2.0 (`-std=c++23 -O3 -march=native -mtune=native -DNDEBUG`)
- **OS / Kernel**: Linux x86_64
- **System Tuning**: Hugepages (2MB), `mlockall(MCL_CURRENT | MCL_FUTURE)`, 8MB stack pre-faulting, zero-syscall hot path runtime

---

## 1. Summary Comparison: Baseline vs Optimized Pipelined Prefetch

| Pipeline Stage / Benchmark | Baseline (No Prefetch) | Pipelined Prefetch | SoA Table + Switch Parser + Flags | Net Latency Reduction |
| :--- | :--- | :--- | :--- | :--- |
| **Full System Parser + OrderBook** | 40.50 ns / msg | 28.91 ns / msg | **13.11 ns / msg** | **-67.6%** (**76.23M msg/s**) |
| **Zero-Copy Ingest & Parse (UMEM)** | 28.50 ns / msg | 22.87 ns / msg | **21.50 ns / msg** | **-24.6%** (**46.51M msg/s**) |
| **Wire-to-OrderBook (Min Latency)** | 35.00 ns | 27.00 ns | **26.00 ns** | **-25.7%** |
| **Wire-to-OrderBook (p50 Median)** | ~68.00 ns | 45.00 ns | **41.00 ns** | **-39.7%** |
| **Tick-to-Trade Decision (p50)** | ~79.00 ns | 54.00 ns | **50.00 ns** | **-36.7%** |
| **Full Tick-to-Wire (Min Latency)** | ~38.00 ns | 23.00 ns | **17.00 ns** | **-55.3%** |
| **Full Tick-to-Wire (p50 Median)** | ~84.00 ns | 51.00 ns | **49.00 ns** | **-41.7%** |
| **Full Tick-to-Wire (p99.99)** | ~1,850.00 ns | 651.00 ns | **758.00 ns** | **-59.0% tail drop** |

---

## 2. Microbenchmark Breakdown

### Benchmark A: Full System Benchmark (`./build/full_system_benchmark`)
*Measures end-to-end ITCH parsing, orderbook hash table insertion/modification/cancellation, and observable top-of-book reads.*
- **Iterations**: 1,000,000 messages
- **Total Runtime**: 28.9065 ms
- **Average Latency**: **28.91 ns / msg**
- **Sustained Throughput**: **34.59 Million msgs / sec**

### Benchmark B: Zero-Copy Hugepage Market Data Ingestion (`./build/zero_copy_benchmark`)
*Measures NIC DMA directly into pinned 2MB hugepage UMEM frames and zero-copy in-place parsing.*
- **Sample Count**: 5,000,000 messages
- **Total Runtime**: 114.367 ms
- **Average Latency**: **22.87 ns / msg**
- **Sustained Throughput**: **43.72 Million msgs / sec**

### Benchmark C: Wire-to-OrderBook & Tick-to-Trade (`./build/tick_to_trade_benchmark`)
*Sample Size: 500,000 samples after warmup.*

#### Wire-to-OrderBook (Hardware DMA -> L1 -> Book Update)
```
  Min Latency:             27.00 ns
  Mean (Average):          56.99 ns
  ---------------------------------
  p50 (Median):            45.00 ns
  p90:                     95.00 ns
  p99:                    284.00 ns
  p99.9:                  449.00 ns
  p99.99:                 683.00 ns
  Max (Worst tail):     15256.00 ns
```

#### Tick-to-Trade (Hardware DMA -> Book -> Strategy Signal Decision)
```
  Min Latency:             36.00 ns
  Mean (Average):          65.93 ns
  ---------------------------------
  p50 (Median):            54.00 ns
  p90:                    104.00 ns
  p99:                    293.00 ns
  p99.9:                  460.00 ns
  p99.99:                 831.00 ns
  Max (Worst tail):     15265.00 ns
```

### Benchmark D: Full Tick-to-Wire Egress (`./build/full_tick_to_wire_benchmark`)
*Hardware DMA RX -> Book Update -> Fast Risk Checks -> OUCH Frame Assembly -> NIC TX Ring Egress*
```
  Min Latency:             23.00 ns
  Mean (Average):          59.63 ns
  ---------------------------------
  p50 (Median):            51.00 ns
  p90:                    101.00 ns
  p99:                    276.00 ns
  p99.9:                  450.00 ns
  p99.99:                 651.00 ns
  Max (Worst tail):     16954.00 ns
```

---

## 3. Engineering Analysis & Why the Numbers Improved

### Cache Line Dynamics & Hash Bucket Geometry
- Each `OrderBook` maintains an open-addressed hash table of $2^{20}$ slots (1,048,576 entries of 16-byte `IndexEntry`), requiring **16 MB** of address space.
- Because 16 MB strictly exceeds the machine's shared **12 MB L3 cache**, random order lookups previously caused LLC line misses, incurring **50–70 ns DRAM stall penalty** per order modification or delete.
- With **`OrderBook::prefetch_order_bucket(uint64_t ref)`** using `_mm_prefetch(..., _MM_HINT_T0)`, bucket addresses are prefetched one step in advance during iteration $i$ while packet $i+1$'s order reference is resolved.

### Software Pipelining (`i+1` Frame Lookahead)
- The ring polling loop batch-reads descriptors in chunks of up to 8 items (`dequeue_batch`).
- Before completing execution of frame $i$, frame $i+1$'s memory is prefetched into L1 cache, decoding only the ITCH message header (18 bytes) to trigger the hash prefetch.
- Memory access latency to both the raw packet buffer and the hash table bucket is completely hidden under arithmetic and bitset operations of message $i$.

### Zero-Syscall / Zero-Allocation Purity
- Guaranteed zero dynamic memory allocations (`new`, `malloc`) on hot paths.
- All non-essential runtime console outputs (`std::cout`) stripped from fast-path loops.
- `mlockall` and prefaulted stack ensure page faults never occur during market hours.
