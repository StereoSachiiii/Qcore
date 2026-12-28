# Build and Run

> Legacy `hft-engine` documentation. QuantCore build defaults and migration phases live in [design/migration.md](../design/migration.md). This document applies until the legacy engine is removed in Phase 4.

This guide covers prerequisites, CMake targets and presets, the helper scripts, and the
command-line interfaces for `hft_engine` and `market_feeder`.

## 1. Supported Platform and Prerequisites

The code targets **Linux x86_64**. The low-latency paths rely on Linux/POSIX APIs and
x86 builtins:

- `mlockall`, `mmap`/`MAP_HUGETLB`, `madvise`, POSIX shared memory (`shm_open`), and
  `pthread_setaffinity_np` in the engine and shared-DMA transport.
- AF_XDP (`libbpf` / `libxdp`) for the live NIC mode.
- x86 intrinsics such as `__rdtscp`, `_mm_prefetch`, `_mm_pause`, `_tzcnt_u64`/`_lzcnt_u64`-style
  bit operations (`__builtin_ctzll`/`__builtin_clzll`).

Windows has some compatibility code (MSVC flags, `VirtualAlloc`, a stub
`LinuxAfXdpSocket`), but the shared-memory channel includes POSIX headers unconditionally
and `market_feeder` only includes socket headers on Linux/macOS. The full engine/feeder
does not build on Windows as-is. See [Limitations](ARCHITECTURE.md#11-known-limitations-and-caveats).

### Required

- **CMake** 3.15 or newer.
- **C++23 compiler** with GCC/Clang optimization support. The benchmark logs were
  produced with GCC 15.2.0; use a recent GCC or Clang toolchain. The project uses
  `std::aligned_storage_t` (deprecated in C++23) and GCC/Clang attributes/flags.
- **libbpf and libxdp development packages** (headers and libraries). On Linux,
  `src/core/network/af_xdp_socket.hpp` includes `<bpf/bpf.h>` and one of
  `<xdp/xsk.h>` / `<bpf/xsk.h>` unconditionally, so the headers are needed to compile
  targets that include `engine.hpp` even if you only intend to use shared-memory mode.
  CMake discovers library/include paths through `pkg-config` (`libbpf`, `libxdp`).
- **pkg-config** is recommended so CMake can find libbpf/libxdp.

On Debian/Ubuntu-style distributions the packages are typically:

```bash
sudo apt-get install build-essential cmake ninja-build pkg-config \
    libbpf-dev libxdp-dev util-linux ethtool iproute2
```

Package names vary by distribution (for example `libbpf-devel` and `libxdp-devel` on
Fedora-family systems). `util-linux` provides `taskset`, which `build_and_run.sh` uses.

### Optional / Environment Dependent

- **Ninja** for the CMake presets (the scripts do not require a particular generator).
- **2 MiB hugepages** and a raised memlock limit for the lowest-jitter runs.
  `HugepageMemory` and `SharedDmaChannel` fall back to normal pages/`mlock` when hugepages
  are unavailable, but performance results will differ.
- **Root/sudo** for `scripts/tune_low_latency.sh` and NIC/kernel tuning.
- **ethtool** for the veth/NIC tuning helpers.

The example environment in `BENCHMARK_LOGS.md` is:

- Intel Core i5-11400H (6 cores / 12 threads), 11th Gen
- Linux x86_64, GCC 15.2.0, 2 MiB hugepages, memory locking enabled

## 2. Manual Configure and Build

### Standard single-config Linux build

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
```

With the default Unix Makefiles generator the executables are written directly to
`build/`:

- `build/hft_engine`
- `build/market_feeder`
- `build/orderbook_test`, `build/bitset_test`, `build/strategy_test`,
  `build/object_pool_test`
- `build/full_system_benchmark`, `build/realistic_itch_benchmark`,
  `build/queue_benchmark`, `build/zero_copy_benchmark`, `build/tick_to_trade_benchmark`,
  `build/full_tick_to_wire_benchmark`

On a multi-configuration generator (for example Visual Studio), executables normally
land under `build/<Config>/`, which is why some older README snippets say
`./build/Release/...`. On Linux single-config builds use `build/<name>`.

To build only the two runtime binaries:

```bash
cmake --build build --target hft_engine market_feeder -j"$(nproc)"
```

### CMake presets

`CMakePresets.json` defines:

| Preset | Base | Generator / compiler | Notes |
| :--- | :--- | :--- | :--- |
| `x64-debug` | `windows-base` | Ninja, `cl.exe` | MSVC Debug-ish flags plus ASAN flags; full project is Linux-oriented |
| `x64-release` | `windows-base` | Ninja, `cl.exe` | `/O2 /GL /LTCG /DNDEBUG` |
| `linux-debug` | `linux-base` | Ninja, `clang++` | Debug, `-fsanitize=address,undefined -fno-omit-frame-pointer -Werror` |
| `linux-release` | `linux-base` | Ninja, `clang++` | Release, `-O3 -march=native -flto -DNDEBUG` |

`windows-base` and `linux-base` are hidden helper presets. Preset builds use
`out/build/<preset-name>/`, for example:

```bash
cmake --preset linux-release
cmake --build out/build/linux-release -j"$(nproc)"
./out/build/linux-release/full_system_benchmark
```

Note that `CMakeLists.txt` also adds its own compile/link options globally (see below),
so the preset flags are combined with those options rather than replacing them.

### Compiler and linker flags from `CMakeLists.txt`

For 64-bit GCC/Clang:

```text
-O3 -march=native -funroll-loops -fstrict-aliasing -fomit-frame-pointer
-flto -fno-plt -fno-semantic-interposition -fdata-sections -ffunction-sections
-fno-rtti -fno-threadsafe-statics -mprefer-vector-width=256
-Wall -Wextra -Wno-unused-parameter
```

Linking prefers `gold` if found (`-fuse-ld=gold -flto -Wl,--gc-sections -Wl,-O3
-Wl,-z,now -Wl,-z,relro`), otherwise uses the default linker with the same `-flto`,
GC-sections, and hardening flags. The 32-bit branch uses `-march=i686 -mfpmath=sse
-msse4.2`.

For MSVC: `/W4 /WX /Ot /Oi /O2 /GL /Gy /arch:AVX2 /Ob2 /fp:fast /GS- /GF /Oy`,
LTCG and whole-program optimization in Release.

Important build behavior:

- These performance flags are added unconditionally to all targets; they are not gated
  on `CMAKE_BUILD_TYPE`. A `Debug` build therefore still gets `-O3`, LTO, and
  `-march=native` from `CMakeLists.txt`.
- `-march=native` makes the binary host-specific; do not distribute a binary built on
  one CPU model to a different machine and expect identical flags/code generation.
- There is no `enable_testing()`/`add_test()` in `CMakeLists.txt`, so `ctest` sees no
  tests. Tests are standalone executables that return nonzero on `assert` failure (when
  `NDEBUG` is not defined).

### Options

| Option | Default | Effect |
| :--- | :--- | :--- |
| `USE_ASAN` | `OFF` | Adds AddressSanitizer flags (`-fsanitize=address` on GCC/Clang, `/fsanitize=address` on MSVC). On Linux compile flags also include LTO/optimization. |
| `PGO_GENERATE` | `OFF` | GCC/Clang only: adds `-fprofile-generate=${CMAKE_BINARY_DIR}/pgo` to compile/link flags. |
| `PGO_USE` | `OFF` | GCC/Clang only: adds `-fprofile-use=${CMAKE_BINARY_DIR}/pgo -fprofile-correction` to compile/link flags. MSVC ignores these options. |

Example configure:

```bash
# Sanitizer build
cmake -B build-asan -DCMAKE_BUILD_TYPE=Debug -DUSE_ASAN=ON
cmake --build build-asan -j"$(nproc)"
```

PGO is a two-step manual process. `PGO_GENERATE=ON` and `PGO_USE=ON` are mutually
exclusive in the `if/elseif` block (generate wins if both are set). Profile data is
expected under `<build-dir>/pgo`.

```bash
# 1. Build with instrumentation
cmake -B build-pgo -DCMAKE_BUILD_TYPE=Release -DPGO_GENERATE=ON
cmake --build build-pgo -j"$(nproc)"

# 2. Run representative workloads (for example full_system_benchmark)
./build-pgo/full_system_benchmark

# 3. Rebuild using profiles from the same build directory
cmake -B build-pgo -DCMAKE_BUILD_TYPE=Release -DPGO_USE=ON -DPGO_GENERATE=OFF
cmake --build build-pgo -j"$(nproc)"
```

`scripts/build_and_tune.sh` configures with `-DPGO_USE=ON` but does not contain a
profile-generation stage. If `build/pgo` has no profile data, the compiler may warn
about missing profile files and fall back to normal optimization; the script does not
fail solely because of that, but the build is not truly profile-guided until profiles
exist.

## 3. Helper Scripts

All scripts assume bash and are intended for Linux.

### `scripts/build_and_tune.sh [interface]`

What it does:

1. If `scripts/tune_low_latency.sh` exists, runs it. If already root, runs directly;
   otherwise tries non-interactive `sudo` (`sudo -n true`) and runs with sudo. If sudo
   requires a password it only prints a reminder and continues.
2. Configures `${repo}/build` with `-DCMAKE_BUILD_TYPE=Release -DPGO_USE=ON`.
3. Builds all targets with `cmake --build build -j"$(nproc)"`.

The optional positional `interface` argument is forwarded to `tune_low_latency.sh` for
NIC-specific tuning. If omitted, the tuning script auto-detects the first non-loopback
interface.

After the build, binaries are in `build/` (assuming a single-config generator such as
Makefiles or Ninja).

### `scripts/tune_low_latency.sh [interface]`

A kernel/NIC jitter-reduction checklist that also applies several system changes. It
expects root for most operations and is not a read-only diagnostic. Among other things
it:

- checks `/proc/cmdline` for `isolcpus`, `nohz_full`, and `rcu_nocbs` and prints
  suggested GRUB parameters;
- reports SMT sibling topology for CPUs 1 and 2 and prints how to disable SMT;
- stops/disables `irqbalance` if present and writes IRQ `smp_affinity` masks to core 0;
- checks `ulimit -l` and prints recommended `memlock`/`rtprio` limits;
- sets the CPU frequency governor to `performance` where available;
- sets `perf_event_paranoid` to `-1` and `kptr_restrict` to `0`;
- mounts `resctrl` if Intel RDT/CAT is detected and creates an `hft_isolated` class of
  service directory;
- for the target interface (or auto-detected interface): disables adaptive RX/TX
  interrupt coalescing and sets `rx-usecs`/`tx-usecs` to `0`, and tries to set RX/TX ring
  sizes to 4096 via `ethtool`;
- configures `net.core.busy_read`, `busy_poll`, `netdev_max_backlog`, `rmem_max`, and
  `wmem_max` via `sysctl`.

Most commands suppress failures with `|| true`, but the script uses `set -euo pipefail`
and changes host-wide settings. Review it before running on a shared machine. It does
not automatically configure hugepages; configure hugepages and memlock limits for your
system separately if you want the `MAP_HUGETLB` paths to succeed.

### `scripts/build_and_run.sh [mode] [options]`

Usage:

```text
./scripts/build_and_run.sh [benchmark|shm|af_xdp <interface>] [options]

Options:
  --count <N>         Number of messages to feed in SHM mode (default: 1,000,000)
  --engine-core <C>   CPU core to pin HFT engine (default: 1)
  --feeder-core <C>   CPU core to pin market feeder (default: 2)
  -h, --help          Show usage
```

The script always runs `build_and_tune.sh` first (using the interface argument for
`af_xdp`, or empty otherwise). Modes:

- **`benchmark` (default)** — builds, then runs three benchmarks under `taskset -c
  <engine-core>`:
  - `build/full_system_benchmark`
  - `build/tick_to_trade_benchmark`
  - `build/full_tick_to_wire_benchmark`

  It does not run `zero_copy_benchmark`, `realistic_itch_benchmark`,
  `queue_benchmark`, or tests.

- **`shm`** — starts `build/hft_engine --shm -c <engine-core>` in the background,
  sleeps 300 ms, starts `build/market_feeder --shm --synthetic --count <count> -c
  <feeder-core>`, sleeps 500 ms, and on exit sends `SIGINT` to the engine. The engine
  prints PnL statistics when it stops.

  Two important caveats:
  1. The synthetic feeder sends `A` (Add Order) messages for locate `1`, while the
     engine's non-empty whitelist clears the ITCH interest mask. Without a Stock
     Directory (`R`) message for locate `1`, synthetic frames are dropped by the parser
     even though the engine's processed-packet count increments. Use an ITCH replay
     containing directory messages for whitelisted symbols for a meaningful run.
  2. The fixed 300 ms sleep is a startup race. If the engine has not created the shared
     memory segment yet, the feeder can create its own segment first and then wait
     forever on `engine_ready` while the engine later unlinks/recreates the segment.
     Starting the engine manually and waiting for its "Engine is ready" message before
     launching the feeder is more reliable.

- **`af_xdp <interface>`** — runs `build_and_tune.sh <interface>` and then
  `exec build/hft_engine --iface <interface> -c <engine-core>`. The engine loops until a
  stop signal/strategy stop; it does not launch a feeder.

The script requires `taskset` and uses `sleep`, `kill`, and `wait`. `build_and_run.sh`
does not forward `--queue`, `--no-zero-copy`, `--rate`, or `--file`; invoke the binaries
directly when those options are needed.

### `scripts/setup_veth.sh`

Creates a veth pair `veth_engine` (192.168.100.1) and `veth_market` (192.168.100.2),
sets both to MTU 9000, brings them up, and disables GRO/GSO/TSO/LRO offloads when
`ethtool` is available. It requires root and `iproute2`.

This is only a network interface setup helper. The repository does not include a BPF/XDP
redirect program to steer packets on `veth_engine` into an AF_XDP socket, and the
feeder's `--iface` argument currently only selects/prints network mode; it does not bind
the UDP socket to that interface with `SO_BINDTODEVICE`. In addition, veth drivers may
not support AF_XDP zero-copy and will fall back to copy mode. Treat `setup_veth.sh` as
infrastructure for experiments, not a complete AF_XDP test harness.

## 4. `hft_engine`

### Synopsis

```text
hft_engine --shm [--cpu <core>]
hft_engine --iface <interface> [--queue <queue_id>] [--cpu <core>] [--no-zero-copy|--copy]
hft_engine /<custom_shm_name> [--cpu <core>]
```

`--help` / `-h` prints the built-in usage text.

### Options

| Option | Argument | Meaning |
| :--- | :--- | :--- |
| `--shm`, `--dma` | none | Use shared-memory DMA mode with the default segment `/hft_nic_dma_channel`. |
| `--iface`, `-i` | interface name | Use AF_XDP live mode on the named network interface (for example `eth0` or `veth_engine`). |
| `--cpu`, `-c` | core id | Pin the engine thread to a CPU core with `pthread_setaffinity_np` on Linux. |
| `--queue`, `-q` | queue id | AF_XDP hardware RX queue id (default `0`). |
| `--no-zero-copy`, `--copy` | none | Disable AF_XDP zero-copy; request copy/SKB-mode bind. |
| `--help`, `-h` | none | Print usage and exit. |
| positional argument | target | If no mode option has set the target, the first non-option argument is used as the target. A value starting with `/` is treated as a custom shared-memory segment name; any other value is treated as an AF_XDP interface name. |

Option parsing is simple left-to-right: later options overwrite earlier target-setting
options. There is no explicit custom-shm flag; use a positional name beginning with `/`
(or the default name) with the engine.

### Startup and runtime behavior

- On Linux, `main` calls `mlockall(MCL_CURRENT | MCL_FUTURE)` and touches a 2 MiB stack
  buffer. Failure of `mlockall` only logs a notice.
- Constructs `SimpleMarketMaker` with 104 hard-coded tickers, installs `SIGINT`/`SIGTERM`
  handlers that call `request_stop()`, creates `HFTEngine<SimpleMarketMaker>`, and adds
  the 104 tickers to the order-book manager's whitelist.
- Prints the mode, runs the engine loop, catches `std::exception` and prints an error,
  then prints execution time and PnL summary.
- The printed `Symbols Active:` metric is `tickers.size()` (the configured list size),
  not a count of locates that received directory messages or traded.
- In AF_XDP mode, the socket is initialized with zero-copy requested; if the driver bind
  fails, the code logs a warning and retries in copy mode. `--no-zero-copy` skips the
  zero-copy attempt. The main executable does not send orders on the wire; the reference
  strategy uses `VirtualMatcher` simulated fills.
- Stopping: `SIGINT`/`SIGTERM` requests strategy stop. In shared-memory mode the loop
  also checks `channel.layout()->should_stop`, though the current feeder never sets it.
  The strategy can also stop itself when total PnL reaches its stop-loss threshold.

### Shared-memory mode details

The engine creates (and first unlinks) the shared-memory segment, maps the ring layout
and 32 MiB frame area, and sets `engine_ready`. It polls up to 8 descriptors per batch,
prefetches the next frame and order-hash bucket, processes messages, recycles frame
addresses into `fill_ring`, and updates `total_rx_packets`. It does not unlink the
segment on shutdown; a stale `/dev/shm` entry can remain until the next engine start or
manual cleanup.

The names accepted by the engine and feeder must match. `SharedDmaChannel` also locks
the mapping with `mlock` on Linux, which counts against the memlock limit.

### AF_XDP mode details

- Allocates a 16 MiB UMEM (4,096 frames × 4,096 bytes) through `HugepageMemory` (2 MiB
  hugepages by default).
- Creates a 4,096-entry fill/completion/RX/TX XSK socket on the requested interface and
  queue.
- Polls RX in batches of up to 64 and recycles frames to the fill ring. There is no TX
  submission in the main engine loop.
- No XDP program/BPF object is included in this repository; packets must already be
  steered into the XSK by your system's XDP setup. Root privileges/capabilities and a
  driver supporting AF_XDP are typically required.

## 5. `market_feeder`

### Synopsis

```text
market_feeder [options]
```

Defaults: shared-memory mode on `/hft_nic_dma_channel`, synthetic generator off,
CPU core 2, unlimited rate (`--rate 0`), unlimited count (`--count 0`), UDP destination
`127.0.0.1:19998`.

### Options

| Option | Argument | Meaning |
| :--- | :--- | :--- |
| `--file` | path | Replay a length-prefixed ITCH 5.0 binary file. Selects shared-memory mode. |
| `--shm` | optional name | Use shared-memory DMA; optional next argument (if it does not start with `-`) overrides the default segment name. |
| `--iface` | name | Switch to network/UDP injection mode and record an interface name for display. Sets `use_shm = false`. |
| `--ip` | IPv4 address | UDP destination address; sets `use_shm = false`. |
| `--port` | port | UDP destination port; sets `use_shm = false`. |
| `--cpu`, `-c` | core id | Pin the feeder process (default core 2). |
| `--rate` | messages/sec | Throttle to an approximate average rate; `0` means unlimited. |
| `--count` | N | Stop after N messages; `0` means unlimited. |
| `--synthetic` | none | Generate synthetic Add Order messages instead of replaying a file. |
| `--help`, `-h` | none | Print usage and exit. |

Mode selection is order-dependent: `--file` and `--shm` set shared-memory mode, while
`--iface`, `--ip`, or `--port` set network/UDP mode. Whichever appears last wins. The
`--synthetic` flag suppresses file replay even if `--file` was supplied (the file is
not opened when `synthetic` is true).

### Shared-memory replay/generation

- Hardware detection: `market_feeder` tries to attach to the existing segment; if that
  fails it creates the master segment itself. It then waits until `engine_ready`
  becomes true (polling every 50 ms) before streaming. **Start the engine first** for
  reliable handshaking.
- File framing: each record is a 2-byte big-endian length followed by that many payload
  bytes (SoupBinTCP-style length-prefixed ITCH). The reader uses an 8 KiB copy buffer;
  zero-length records and records larger than 8,192 bytes are skipped with `continue`,
  and truncated records terminate replay. End of file ends the feeder loop.
- Synthetic message: 36-byte ITCH Add Order (`A`) with locate `1`, timestamp
  `1,000,000 + ref`, 8-byte big-endian order ref starting at `1,000,000`, 4-byte shares
  `100`, symbol bytes `"AAPL    "`, side alternating `B`/`S`, and price `15000 +
  (msg_count % 100)` (raw ITCH price units). No Stock Directory (`R`) or delete/cancel
  messages are generated.
- Frame handling: the feeder copies each payload into UMEM frame slot
  `(frame_idx++ % 8192) * 4096` and enqueues a descriptor into `rx_ring`. It does not
  dequeue from `fill_ring`; the engine's frame recycling is advisory in this flow.
- Rate limiting is approximate: in shared-memory mode it checks the schedule every
  1,000 messages and sleeps when ahead of the target average; in UDP mode the check
  interval is 500 messages.
- Prints telemetry periodically (roughly every 500,000 messages when at least one
  second has elapsed) and a final summary with packets, bytes, elapsed time, and average
  throughput.
- `SIGINT`/`SIGTERM` stop the loop via a `volatile bool` flag.

A file replay only drives the strategy for symbols that are in the engine whitelist and
have received an `R` (Stock Directory) message so the parser interest mask and strategy
activation are set. The synthetic feeder does not include `R` messages.

### UDP/network injection mode

- Opens an IPv4 `SOCK_DGRAM` socket and sends 36-byte synthetic ITCH Add Order payloads
  to `dest_ip:dest_port` using `sendto`.
- Only synthetic messages are sent; `--file` is not used in this mode.
- `--iface` is printed but not applied to the socket (`SO_BINDTODEVICE` is not called).
- This is a generic UDP injector for experiments. `hft_engine` has no plain userspace
  UDP receive mode; its network mode is AF_XDP. The included loopback/UDP tests and
  unregistered benchmarks implement their own test receiver loops.

## 6. Common Workflows

### Start shared-memory engine with a real ITCH replay

Start the engine in one shell, wait for readiness, then start the feeder. For example:

```bash
# Terminal 1: engine, pinned to core 1
./build/hft_engine --shm -c 1

# Terminal 2: feeder, pinned to core 2, replaying a length-prefixed ITCH file
./build/market_feeder --file path/to/feed.itch --shm -c 2 --rate 100000 --count 1000000
```

Use `Ctrl-C`/`SIGINT` on the engine when done so it prints its PnL summary. The file
should contain `R` messages for the whitelisted symbols you want to trade, followed by
the relevant order events.

### Custom shared-memory name

```bash
./build/hft_engine /my_hft_channel -c 1
./build/market_feeder --shm /my_hft_channel -c 2 --synthetic --count 100000
```

(Remember the synthetic/whitelist caveat above.)

### AF_XDP NIC mode

```bash
sudo ./build/hft_engine --iface eth0 --queue 0 --cpu 1
```

If the driver rejects zero-copy, the engine retries copy mode automatically; to force
copy mode directly use `--no-zero-copy` (or `--copy`). Your environment must steer
packets to the XSK; see the limitations in [ARCHITECTURE.md](ARCHITECTURE.md).

### Scripted demo/quick runs

```bash
# Build and run the three-benchmark suite under taskset
./scripts/build_and_run.sh benchmark --engine-core 1

# Build, launch shared-memory engine + synthetic feeder (see caveats)
./scripts/build_and_run.sh shm --count 1000000 --engine-core 1 --feeder-core 2

# Build and launch AF_XDP engine on an interface
./scripts/build_and_run.sh af_xdp eth0 --engine-core 1
```

## 7. Building and Running Tests

`CMakeLists.txt` registers only these test executables:

- `orderbook_test` (`tests/orderbook_test.cpp`)
- `bitset_test` (`tests/bitset_test.cpp`)
- `strategy_test` (`tests/strategy_test.cpp`) — known pre-existing assertion failure
- `object_pool_test` (`tests/object_pool_test.cpp`)

There is no CTest registration. Also, the tests use `assert`, so a Release build with
`-DNDEBUG` compiles the assertions out. For a meaningful test build, use a configuration
without `NDEBUG`:

```bash
cmake -B build-tests -DCMAKE_BUILD_TYPE=Debug
cmake --build build-tests -j"$(nproc)" \
  --target orderbook_test bitset_test object_pool_test strategy_test

./build-tests/orderbook_test
./build-tests/bitset_test
./build-tests/object_pool_test
./build-tests/strategy_test   # expected to fail currently
```

Note that `CMakeLists.txt` still adds `-O3`/LTO/`-march=native` in a Debug build; it is
the absence of `NDEBUG` that keeps `assert` active. A Release build with assertions
disabled may appear to "pass" while executing no checks.

Other test `.cpp` files in `tests/` are not registered in CMake and must be compiled
manually if desired. See [BENCHMARKS_AND_TESTS.md](BENCHMARKS_AND_TESTS.md) for the
inventory and caveats.

## 8. Troubleshooting

| Symptom | Likely cause / action |
| :--- | :--- |
| Missing `<bpf/bpf.h>` or `<xdp/xsk.h>` at compile time | Install libbpf and libxdp development packages, plus pkg-config, so CMake can find headers/libraries. |
| CMake links fail for `xsk_*` symbols | pkg-config did not find `libbpf`/`libxdp`; install the libraries and ensure `PKG_CONFIG_PATH` is set, then reconfigure from a clean build directory. |
| `AF_XDP` init fails or falls back to copy mode | Interface/queue not bound to the XSK, driver lacks zero-copy support, or insufficient privileges. Try `--no-zero-copy`, verify queue id, and ensure an XDP redirect/attach setup steers traffic to the socket. |
| Feeder prints "Waiting for Engine handshake..." forever | The engine was not started first or is using a different segment name; a feeder-created segment may have been recreated by the engine. Ensure the engine is running and ready, use the same shm name, and remove stale `/dev/shm/<name>` if needed. |
| `mlockall` notice, hugepage fallback, or `[AF_XDP]` hugepage failure | Raise `ulimit -l`/configure memlock limits and configure hugepages (`vm.nr_hugepages`). Fallbacks exist but latency/memory behavior changes. |
| Synthetic `shm` run shows processed packets but no PnL/strategy activity | The engine whitelist clears the parser interest mask and the synthetic feeder sends only Add Orders for locate `1`, with no `R` messages. Replay real ITCH including Stock Directory messages or adjust the whitelist/interest setup. |
| Engine exits early with a stop-loss message | `SimpleMarketMaker` requests stop when total PnL ≤ −2000.0. Check feed/strategy assumptions and PnL behavior; this is simulation code. |
| `taskset: command not found` in `build_and_run.sh` | Install `util-linux`, or run the binaries directly with `--cpu`/`-c`. |
| Tests "pass" without checking anything | You built with `-DNDEBUG`/Release and `assert` was compiled out. Use a Debug/no-`NDEBUG` build. `strategy_test` still fails due to the known logic/test issues. |
| PGO build warns about missing profile data | `build_and_tune.sh` passes `PGO_USE=ON` without generating profiles. Generate profiles in `build/pgo` first or remove that option. |
| Windows build fails with POSIX headers/symbols | Expected for the full engine/feeder; target Linux x86_64. |
