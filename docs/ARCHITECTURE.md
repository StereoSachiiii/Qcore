# Architecture

> Legacy `hft-engine` documentation. QuantCore design lives in [design/architecture.md](../design/architecture.md). This document applies until the legacy engine is removed in Phase 4.

This document describes how `hft-engine` turns NASDAQ ITCH 5.0 bytes into order book
updates, strategy decisions, and simulated fills. It also records the memory layout,
concurrency model, configuration assumptions, and current limitations of the code.

## 1. Purpose and Mental Model

`hft-engine` is a single-threaded hot-path feed handler and simulated trading engine:

- **Input:** NASDAQ ITCH 5.0 messages, either raw payloads or Ethernet/IPv4/UDP frames
  carrying an ITCH payload.
- **State:** one `OrderBook` per stock locate, plus per-symbol strategy state and
  positions.
- **Output:** no live exchange egress in the main executable. The reference strategy
  records simulated fills through `VirtualMatcher` and `PositionManager`. A separate
  OUCH 5.0 order formatter, risk checker, and TX ring path exists for benchmarks and
  future live execution.

Price fields are stored as the raw unsigned ITCH fixed-point value (the ITCH convention
is four decimal places, so `1500000` represents `150.0000`). Quantities are shares.
Stock locates are `uint16_t` identifiers supplied by the feed and map one-to-one to
order books and strategy state arrays.

> The repository folder is named `backtesting_engine`, but there is no historical
> bar/event replay loop or offline backtest report generator here. It is an online
> feed processor with a built-in fill simulator.

## 2. High-Level Data Flow

```text
                           ┌──────────────────────────────┐
  ITCH replay file ───────►│  market_feeder               │
  or synthetic generator   │  (separate OS process)       │
                           └──────────────┬───────────────┘
                                          │ descriptors + 4096-byte UMEM frames
                                          ▼
                           ┌──────────────────────────────┐
                           │  SharedDmaChannel            │
                           │  POSIX shared memory         │
                           │  rx_ring / fill_ring / UMEM  │
                           └──────────────┬───────────────┘
                                          │ run_shared_dma()
                                          ▼
┌───────────────┐         ┌──────────────────────────────────────────────┐
│ Linux NIC /   │─AF_XDP─►│ hft_engine (HFTEngine<StrategyType>)         │
│ packets       │         │                                              │
└───────────────┘         │  process_message()                           │
                          │    ├─ strip Ethernet/IPv4/UDP if present     │
                          │    ├─ ITCHParser::parse()                    │
                          │    ├─ Strategy::on_event()                   │
                          │    ├─ OrderBookManager::process_order()      │
                          │    ├─ OrderBook mutation                     │
                          │    ├─ Strategy::on_order_book_update()       │
                          │    └─ Strategy::on_trade() for P/E           │
                          │                                              │
                          │  SimpleMarketMaker                           │
                          │    ├─ signals: microprice, depth, OFI, trades │
                          │    ├─ VirtualMatcher::place_order()          │
                          │    └─ PositionManager / PnLTracker           │
                          └──────────────────────────────────────────────┘
```

### 2.1 Callback Order Inside `HFTEngine::process_message`

For every framed message:

1. **Transport unwrapping.** If byte 0 is not a recognized ITCH message type,
   `process_message` checks for:
   - Ethernet + IPv4 + UDP: `len >= 42`, EtherType `0x0800` at bytes 12–13, IP
     protocol `0x11` (UDP) at byte 23 → payload at offset 42.
   - Ethernet only: `len >= 14` and byte 14 looks like a processable ITCH type →
     payload at offset 14.
   - Otherwise the frame is passed through unchanged as a raw ITCH payload.

   The unwrapping assumes fixed header sizes; VLAN tags and IPv4 options are not
   handled.

2. **Parse.** `ITCHParser::parse(payload, current_order_)` checks the 65,536-entry
   stock-locate interest mask and decodes the message into `Order`. Unknown or
   filtered messages return `false` and stop processing for that frame. `T` (Time) is
   always ignored.

3. **Pre-update strategy callback.** `strategy_->on_event(current_order_, manager_)`
   runs **before** the order book is mutated. The reference strategy uses this to
   observe executions/cancels/replaces against still-present resting orders for its
   queue-position simulation.

4. **Book update.** `OrderBookManager::process_order(current_order_)` applies the
   message and returns the affected `OrderBook*`.
   - `R` (Stock Directory) is special: it updates the whitelist/interest mask, lazily
     creates the book, and returns `nullptr`.
   - For other types, the returned pointer is non-null if a book exists for the locate.
     `S`, `P`, and `Q` are mapped to no-op handlers but still return the book pointer.

5. **Post-update callbacks.** If a book pointer was returned:
   - `strategy_->on_order_book_update(locate, *book, manager_)` is called.
   - If the message type is in `{P, E}`, `strategy_->on_trade(locate, price, shares)`
     is called. Note that `E` (Order Executed) is parsed without a price field, and `C`
     (Order Executed With Price) is not in the trade callback set.

## 3. Ingestion Modes

### 3.1 Shared-Memory DMA (`--shm`, `--dma`)

`SharedDmaChannel` maps a POSIX shared-memory segment (default `/hft_nic_dma_channel`)
containing an emulated DMA layout in `src/core/network/shared_dma_channel.hpp`:

| Field | Size / capacity | Direction | Notes |
| :--- | :--- | :--- | :--- |
| `rx_ring` | 8,192 descriptors (8,191 usable) | feeder → engine | Market-data frames to process |
| `tx_ring` | 8,192 descriptors | engine → feeder (reserved) | Declared in layout; not used by `hft_engine` |
| `fill_ring` | 8,192 descriptors (8,191 usable) | engine → feeder (recycle) | Creator attempts to pre-populate every frame offset (the last one does not fit); the engine returns processed frames, but the current feeder does not dequeue from it |
| `engine_ready` | atomic bool | engine → feeder | Set `true` after the engine maps the segment |
| `feeder_ready` | atomic bool | — | Declared; not set by current feeder |
| `should_stop` | atomic bool | — | Checked by engine; not set by current feeder |
| `total_rx_packets` | atomic `uint64_t` | engine telemetry | Updated after each processed batch |
| `total_tx_packets` | atomic `uint64_t` | — | Declared; not updated |
| `umem_frames` | 8,192 × 4,096 B = 32 MiB | shared | Raw ITCH messages or packets |

Descriptor layout (`PacketDescriptor`): `{ uint64_t addr; uint32_t len; uint32_t flags; }`.
`addr` is a byte offset into `umem_frames`; the helper uses `addr % UMEM_TOTAL_SIZE`.

**Startup order matters.** The engine calls `channel.open(name, /*create=*/true)`, which
first unlinks any existing segment of that name and creates a fresh one. The feeder tries
to attach first and creates a segment only if attach fails, then waits for `engine_ready`.
Start the engine first; a feeder that starts early can attach to a segment the engine later
unlinks. The engine does not unlink the segment when it exits, so the mapping persists in
`/dev/shm` until recreated or removed.

**Engine loop** (`HFTEngine::run_shared_dma`):

- Dequeues up to 8 descriptors at a time.
- For frame `i + 1`, prefetches the next frame and, for order-book-affecting types
  (`A/F/E/C/X/D/U`), prefetches the next order's hash bucket via
  `OrderBook::prefetch_order_bucket`.
- Processes frame `i`, returns its UMEM frame address to `fill_ring`, and updates
  `total_rx_packets`.
- Busy-waits with `_mm_pause()` when the RX ring is empty.

### 3.2 AF_XDP (`--iface`, `-i`)

`LinuxAfXdpSocket` (`src/core/network/af_xdp_socket.hpp`) binds a Linux XSK socket to a
network interface and RX queue:

- UMEM: 4,096 frames × 4,096 bytes = 16 MiB, allocated through `HugepageMemory` (2 MiB
  hugepages by default, with fallback to normal `mmap` in `HugepageMemory`).
- Rings: 4,096-entry fill, completion, RX, and TX rings via libbpf/libxdp XSK helpers.
- Zero-copy mode: `XDP_FLAGS_DRV_MODE` + `XDP_ZEROCOPY` + `XDP_USE_NEED_WAKEUP`. If XSK
  creation fails, the code logs a warning and retries in copy mode (`XDP_FLAGS_SKB_MODE`
  + `XDP_COPY`). `--no-zero-copy`/`--copy` forces the copy path directly.
- Fill ring is pre-populated with every frame offset so the NIC/driver can write incoming
  frames into UMEM.
- `poll_rx(handler, batch)` peeks up to `batch` descriptors (engine passes 64), invokes the
  handler in place on each frame, releases the RX descriptors, and recycles frame
  addresses into the fill ring.

**AF_XDP prerequisites and caveats:**

- Requires Linux, libbpf and libxdp headers/libraries discoverable through `pkg-config`
  (CMake links `libbpf` and `libxdp` when found), plus a driver/NIC that supports AF_XDP
  zero-copy for the chosen queue.
- The repository does not contain an XDP program or BPF object that redirects packets into
  the XSK; an external redirect/attach setup is required if your environment does not
  already steer packets to the socket.
- On non-Linux builds, `LinuxAfXdpSocket` is a stub whose `init()` returns `true` and whose
  `poll_rx()` always returns `0`. Combined with POSIX headers elsewhere in the engine, the
  full engine is not a complete Windows build.
- The AF_XDP live loop does not use the `i + 1` prefetch pipeline that the shared-memory
  loop uses.

### 3.3 Market Feeder

`market_feeder` (`src/feeder/market_feeder.cpp`) is the companion process:

- **Shared-memory mode** (default; `--shm [name]`, or `--file <path>`):
  - If a file is supplied, reads a SoupBinTCP-style stream: 2-byte big-endian length
    followed by that many bytes of ITCH payload.
  - Otherwise generates synthetic 36-byte ITCH `A` (Add Order) messages for locate `1`,
    symbol `AAPL    `, quantity 100, alternating sides, and increasing order references.
  - Copies each message into a UMEM frame and enqueues a descriptor into `rx_ring`.
  - Waits for `engine_ready` before streaming. Supports `--count`, `--rate`,
    `--synthetic`, and `--cpu`.
  - **Synthetic-mode caveat:** the synthetic stream contains only `A` messages for
    locate `1` and no Stock Directory (`R`) messages. The main `hft_engine` executable
    installs a non-empty symbol whitelist, which clears the parser interest mask at
    startup; locate `1` therefore needs an `R` message to become interested. As written,
    `build_and_run.sh shm` / synthetic feeder packets are parsed but dropped before
    order-book processing unless the whitelist/interest setup is adapted.
- **UDP mode** (`--iface`/`--ip`/`--port` switches to it):
  - Sends synthetic 36-byte Add Order messages over a regular `SOCK_DGRAM` socket to
    `dest_ip:port` (default `127.0.0.1:19998`).
  - `--iface` is only printed; it is not bound via `SO_BINDTODEVICE`. `--file` is ignored
    in this mode because `--file` selects shared-memory mode.
  - The main `hft_engine` executable has no plain userspace UDP socket receiver; this mode
    is intended for packet-injection testing on the network path, not for direct
    loopback delivery into `hft_engine`.

CLI option precedence for the feeder is positional/order-dependent: later options such as
`--ip`, `--port`, or `--iface` flip `use_shm` to `false`, while `--file` or `--shm` flip
it back to `true`.

## 4. ITCH Parsing

`ITCHParser` (`src/core/data/itch_file_parser.hpp`) is header-only and uses direct
big-endian reads implemented with `memcpy` + byte swaps so unaligned payloads are safe.

### 4.1 Supported Message Types

| Type | Meaning | Decoded fields stored in `Order` | Book action |
| :--- | :--- | :--- | :--- |
| `A` | Add Order (no MPID) | locate, timestamp, order_ref, side, shares, price | Add |
| `F` | Add Order with MPID | same as `A` | Add |
| `E` | Order Executed | locate, timestamp, order_ref, shares (**no `price` populated**) | Execute (`apply_execute` increments `total_volume_`, then reduces/removes shares via cancel) |
| `C` | Order Executed With Price | `E` fields + printable, price | Dispatched to cancel handler (`apply_cancel`; reduces/removes shares but does **not** increment `total_volume_` and is not treated as a trade callback) |
| `X` | Order Cancel | locate, timestamp, order_ref, shares | Cancel (partial/full) |
| `D` | Order Delete | locate, timestamp, order_ref | Delete |
| `U` | Order Replace | locate, timestamp, old order_ref, new order_ref, shares, price | Replace |
| `R` | Stock Directory | locate, timestamp, 8-byte symbol, market_category | Whitelist/interest + lazy book creation |
| `S` | System Event | locate only | No-op handler |
| `P` | Trade (non-cross) | locate, shares, price (at offsets 20 and 32) | No-op handler + trade callback |
| `Q` | Cross Trade | locate, shares, price (at offsets 20 and 32) | No-op handler |
| `B` | Broken Trade | locate | Parsed by `ITCHParser`; `OrderBookManager` has no handler for it (returns the existing book if one exists), and it is not in the engine's trade callback set. It is also absent from `is_processable`, so a raw `B` frame is never classified as a valid ITCH frame for transport unwrapping, though `parse()` still accepts it. |
| `T` | Seconds | — | Always ignored |
| others (including `H`) | — | — | Rejected (`false`) |

The parser assumes the caller provides a complete, valid ITCH message. It does not verify
message length or bounds before reading fixed offsets.

### 4.2 Interest Mask and Symbol Whitelisting

- `ITCHParser` owns a static `std::array<bool, 65536> interest_mask_`.
- `ITCHParser::init()` sets all entries to `true` (process everything if no whitelist is
  configured).
- `OrderBookManager::add_to_whitelist(symbol)`:
  - On the first call, clears the entire interest mask.
  - Pads the symbol with spaces to 8 bytes and inserts it into an `unordered_set`.
- When an `R` message arrives, `OrderBookManager::process_order` compares its 8-byte
  symbol against the whitelist (or accepts everything if the whitelist is empty), sets
  `interest_mask_[locate] = true`, creates the book lazily, and records the market
  category.
- Non-directory messages for locates whose interest bit is `false` are dropped at parse
  time. `S`, `R`, and `H` bypass the locate interest check because they are
  directory/system messages (though `H` is not implemented and returns `false`).

## 5. Order Book Internals

An `OrderBook` is a non-copyable, non-movable object owning a single `OrderBookMemory`
allocation plus references to shared `Order` and `PriceLevel` object pools owned by
`OrderBookManager`.

### 5.1 Memory Layout

`OrderBookMemory` (`src/core/types/orderbook_memory.hpp`) is a 4096-byte-aligned
structure:

| Region | Size | Purpose |
| :--- | ---: | :--- |
| `keys[262,144]` | 2 MiB | Order reference hash keys (SoA) |
| `orders[262,144]` | 2 MiB | Pointers parallel to `keys` |
| guard padding | 4 KiB | Alignment padding after the hash index (not a protected guard page) |
| `price_levels[2][1,000,000]` | 15.26 MiB | Pointer table for bid/ask price levels |
| guard padding | 4 KiB | Alignment padding after the level tables (not a protected guard page) |
| `bits[2]` | ≈ 248 KiB | Bid and ask `HierarchicalBitset`s |

In total, each lazily created `OrderBookMemory` is about **19.5 MiB** (`sizeof` is
20,459,520 bytes including alignment padding). With all 104 symbols in `main.cpp`
becoming active books this can reach roughly 2.0 GiB just for per-book structures, in
addition to the shared pools below.

Shared pools (`config.hpp`):

| Pool | Capacity | Element size | Approximate storage |
| :--- | ---: | ---: | ---: |
| `Order` | 4,000,000 | 64 bytes (current layout) | ≈ 244 MiB |
| `PriceLevel` | 500,000 | 40 bytes | ≈ 19 MiB |

Both pools are preallocated at construction (64-byte-aligned) with an intrusive free list
stored inside the slots. `OrderBookManager` uses `SingleThreadedObjectPool` (no atomics).

### 5.2 Price Window and Price Levels

- Each book has a base price set from the **first** add after the book becomes empty:
  `base_price_ = first_price - PRICE_WINDOW / 2`, where `PRICE_WINDOW = 1,000,000`.
- Valid indices are `[0, PRICE_WINDOW)`. Adds with prices outside
  `[base_price_, base_price_ + PRICE_WINDOW)` are dropped and counted in
  `out_of_window_drops_`; they are not re-centered dynamically.
- A `PriceLevel` stores `price`, `total_qty`, `head`, `tail`, and `order_count`.
  Orders at a level are kept in arrival order with an intrusive doubly-linked list
  (`Order::prev` / `Order::next`).
- If the last order at a level is removed, the level's bit is reset and the `PriceLevel`
  object is returned to the level pool.

### 5.3 Best Price Discovery with `HierarchicalBitset`

`HierarchicalBitset` (`src/core/hierarchical_bitset.hpp`) is a four-level summary bitmap
over 1,000,000 price indices:

- Level 0: 15,625 × 64-bit words (1,000,000 bits)
- Level 1: 245 × 64-bit words
- Level 2: 4 × 64-bit words
- Level 3: 1 × 64-bit word

`set(i)` updates all four levels. `reset(i)` clears the bit and only clears summary bits
when a lower word becomes zero. `find_first()` (best ask), `find_last()` (best bid),
`find_next(i)`, and `find_prev(i)` walk the hierarchy using `ctz`/`clz` bit instructions,
giving bounded constant-time lookups without scanning the million-entry tables.

### 5.4 Order-Reference Hash Index

Order lookup uses open addressing with linear probing over `INDEX_SIZE = 262,144`
slots:

- Hash function: SplitMix64 finalizer in `hash_util::murmur64(ref)` (despite the name, it
  implements the SplitMix64 mixing constants).
- `0` is the empty-key sentinel; order references are assumed non-zero.
- Deletion uses backward-shift deletion to avoid tombstones.
- There is **no resizing** and no duplicate-reference guard in `index_insert_impl`; the
  table is sized for the expected peak number of live orders per book, and the open issue
  tracker notes assumptions around maximum references and duplicate references.
- Linear probing is bounded only by finding an empty slot; there is no explicit probe
  limit in the current implementation.

### 5.5 Book Operations

| Method | Behavior |
| :--- | :--- |
| `apply_add(ref, side, price, qty, locate, ts)` | Validates price window, allocates `Order`, appends to the level's FIFO queue, inserts into hash index, updates OFI |
| `apply_delete(ref, ts)` | Unlinks order from level, updates `total_qty`/`order_count`, frees level if empty, erases from index, frees `Order`, updates OFI |
| `apply_cancel(ref, qty, ts)` | If `qty >= order.shares`, delegates to `apply_delete`; otherwise decrements order shares and level total qty, updates OFI |
| `apply_execute(ref, qty, ts)` | Adds `qty` to `total_volume_`, then delegates to `apply_cancel` |
| `apply_replace(old_ref, new_ref, qty, price, ts)` | Looks up old order to inherit side/locate, deletes old order, adds new order with new reference/price/qty |
| `qty_at_price(side, price)` | Returns level total quantity at a price, or `0` if outside window/empty |
| `best_bid()` / `best_ask()` | Price of highest bid / lowest ask, or `0` when empty |
| `bid_qty()` / `ask_qty()` | Total quantity at best bid / best ask |
| `mid_price()` | `(best_bid + best_ask) / 2` when both exist; preserves last valid mid otherwise |
| `weighted_mid()` | Microprice using top-of-book bid/ask quantities: `(bid_price * ask_qty + ask_price * bid_qty) / (bid_qty + ask_qty)` |
| `get_imbalance()` | Top-of-book quantity imbalance `(bid_qty - ask_qty) / (bid_qty + ask_qty)` |
| `get_book_imbalance(max_levels)` | Same imbalance summed across up to `max_levels` levels per side |

### 5.6 Order Flow Imbalance (OFI) Signals

OFI is maintained per book:

- `update_ofi()` first computes current best bid/ask. If top-of-book prices have not
  changed since the last update, it returns immediately (lazy fast path).
- Otherwise it walks up to the top five levels per side, weights level deltas by
  `1 / (level + 1)`, accumulates a signed `total_delta`, and updates:
  - `ofi_accumulator_ += (int64_t)total_delta`
  - `ofi_ema_ = OFI_ALPHA * total_delta + (1 - OFI_ALPHA) * ofi_ema_`, with
    `OFI_ALPHA = 0.05`
  - An EMA mean/variance estimate using `ZSCORE_ALPHA = 0.001`
- Exposed metrics: `get_ofi()` (EMA), `get_ofi_zscore()`, `get_ofi_raw()`,
  `get_normalized_ofi()` (raw accumulator divided by `total_volume_`, where volume is
  incremented by executed orders `E`), `get_total_volume()`, `get_last_update_ns()`, and
  `get_drops()`.

## 6. Order Book Manager

`OrderBookManager` (`src/core/order_book_manager.hpp`) owns:

- `std::array<OrderBook*, 65536>` indexed by stock locate, held in a `unique_ptr` and
  initially filled with `nullptr`. Individual `OrderBook` objects are allocated lazily
  with placement new into `alloc_zeroed_aligned(sizeof(OrderBook))` memory; each
  constructor then allocates its own ~19.5 MiB `OrderBookMemory`.
- Shared `Order` / `PriceLevel` pools used by all books.
- A whitelist `unordered_set<std::string>`.
- A static 256-entry function-pointer dispatch table initialized once:
  - `A`, `F` → `apply_add`
  - `E` → `apply_execute`
  - `C`, `X` → `apply_cancel`
  - `D` → `apply_delete`
  - `U` → `apply_replace`
  - `R` → handled before dispatch (directory/whitelist)
  - `S`, `P`, `Q` → `dispatch_noop`

`process_order` returns the affected `OrderBook*` (or `nullptr` for `R`/missing books) so
the engine avoids a second locate lookup. `get_order(locate, ref)` and `get_book(locate)`
provide lookup access for strategies.

`alloc_zeroed_aligned` maps to `mmap(..., MAP_POPULATE)` + `madvise(MADV_HUGEPAGE)` on
Linux, `VirtualAlloc(..., MEM_COMMIT | MEM_RESERVE)` on Windows, and aligned allocation
on other platforms (`src/core/utils/compiler.hpp`).

## 7. Reference Strategy and Simulated Execution

### 7.1 `Strategy` Interface and Static Dispatch

`Strategy` (`src/core/strategy/strategy.hpp`) provides:

- `PositionManager pos_mgr_`
- `stop_requested_` flag with `should_stop()` / `request_stop()`
- `get_pnl(book_mgr)` delegating to `PnLTracker::calculate_pnl`
- `get_position_manager()`

Callbacks are **not virtual** in the base class. `HFTEngine<StrategyType>` is templated
and calls the concrete strategy type's methods directly, so a strategy must implement the
expected methods:

```cpp
void on_event(const Order& event, const OrderBookManager& manager);
void on_order_book_update(uint16_t locate, const OrderBook& book,
                          const OrderBookManager& manager);
void on_trade(uint16_t locate, double price, uint32_t qty);
```

### 7.2 `SimpleMarketMaker`

`SimpleMarketMaker` (`src/core/strategy/market_maker.hpp`) trades a configured symbol
list through `VirtualMatcher`:

- **Activation:** an `R` (Stock Directory) message whose 8-byte symbol matches the
  configured list marks that locate active. Only active locates are processed by the
  strategy/matcher.
- **Signal model** (each order book update with a positive spread):

  ```text
  edge = 0.60 * (microprice - mid)
       + 0.15 * deep_imbalance_5_levels * spread
       + 15.0 * ofi_zscore
       + 8.0  * trade_imbalance_ema
  ```

  where `trade_imbalance_ema` is updated on trades with alpha `0.02`:
  `EMA = 0.02 * (signed_qty / 100) + 0.98 * EMA`, with positive signed quantity when
  the trade price is at/above the last mid, negative otherwise.

- **Quoting rules:**
  - Quote size is fixed at 100 shares.
  - `allow_buy` if position `< 5000`; `allow_sell` if position `> -5000`.
  - If `edge > 0.3 * spread` and position `<= 0`, selling is disabled.
  - If `edge < -0.3 * spread` and position `>= 0`, buying is disabled.
  - Positive positions always allow selling; negative positions always allow buying.
  - The strategy quotes at the current best bid/ask (`quote_bid = bb` or `0`,
    `quote_ask = ba` or `0`) and only calls `place_order` when its stored quote price
    changes.
  - The queue-position input is `book.qty_at_price(side, price)`.
- **Stop loss:** after each update it computes total PnL; if total `<= -2000.0` it prints
  a stop-loss message and requests engine stop.

### 7.3 `VirtualMatcher`

`VirtualMatcher` (`src/core/strategy/virtual_matcher.hpp`) maintains one virtual bid
and ask per locate (`StockOrders` / `VirtualOrder`):

- **Aggressive fills:** `place_order` immediately fills a buy if `price >= best_ask`
  at `best_ask`, or a sell if `price <= best_bid` at `best_bid`. The resulting position
  is updated via `PositionManager::on_fill`.
- **Passive queue model:** otherwise the virtual order is stored with a `volume_ahead`
  value. `on_message` handles `E`, `C`, `X`, `D`, and `U`:
  - For executions (`E`/`C`), execution shares first consume `volume_ahead`; any excess
    fills the virtual order at its quoted price and reduces its remaining quantity.
  - For cancels (`X`) and deletes/replaces (`D`/`U`), the removed shares reduce
    `volume_ahead` (clamped at zero).
  - The incoming event's `order_ref` is looked up in the real book **before** the book
    is mutated by `OrderBookManager`, because `on_event` runs first.
- **Trade prints:** `on_trade` also consumes queue depth / fills the virtual bid or ask
  when the trade price matches the virtual quote.

This is an online approximation of queue priority and execution, not a full exchange
matching engine.

### 7.4 Positions and PnL

- `PositionManager` stores `Position` records indexed by locate and tracks active
  locates in a vector.
- `Position::update_on_fill` updates `net_qty`, `avg_price`, and `realized_pnl`. It
  handles adding to a position (weighted average), closing against an existing
  position, and reversals.
- `PnLTracker::calculate_pnl` sums realized PnL across active positions and marks open
  positions to market using the book mid price; realized and unrealized totals are
  divided by `10000.0` (ITCH four-decimal fixed-point scaling) and summed into
  `PnLSummary::total`.

> **Known issue:** `benchmarks/OPTIMIZATIONS.md` records that `strategy_test` has a
> pre-existing assertion failure. In `Position::update_on_fill`, the closing adjustment
> has the wrong sign: `remaining_qty = signed_fill_qty + (is_buy ? closing_qty : -closing_qty)`
> adds the closing quantity in the same direction as the fill instead of subtracting it,
> so selling 50 against a 100-share long yields `remaining_qty = -100` and overwrites
> `net_qty` with `-100` instead of `50`. Separately, the test uses dollar prices
> (`150.00`, `155.00`) while `PnLTracker` divides by `10000.0`, so even corrected position
> arithmetic would report `0.025` rather than `250.0`. Treat position/PnL behavior as
> reference logic until both are resolved; see
> [BENCHMARKS_AND_TESTS.md §2.1](BENCHMARKS_AND_TESTS.md#21-registered-test-targets).

## 8. Network and Zero-Copy Building Blocks

### 8.1 Hugepage Memory (`HugepageMemory`)

- Linux: `mmap` with `MAP_HUGETLB` for 2 MiB (and `MAP_HUGE_1GB` for 1 GiB), falling
  back to a normal anonymous `mmap` if hugepages are unavailable, then `mlock`.
- Windows: attempts to enable `SeLockMemoryPrivilege`, uses
  `VirtualAlloc(..., MEM_LARGE_PAGES)` when available, falls back to regular
  `VirtualAlloc`, and calls `VirtualLock`.
- Other platforms: `posix_memalign` / `free`.
- Sizes are rounded up to the selected page size.

### 8.2 UMEM and Ring Buffers

- `XdpUmem` (`src/core/network/xdp_umem.hpp`): 32 MiB default UMEM (8,192 frames of
  4,096 bytes), with 2 MiB or 4 KiB backing allocation.
- `PacketRingBuffer`: single-producer/single-consumer ring of `PacketDescriptor` with
  capacity 8,192 (one slot reserved, so 8,191 usable descriptors), acquire/release
  atomics on `producer_head_`/`consumer_tail_`, plus `dequeue_batch`, `peek`,
  `available`.
- `ZeroCopyMarketDataReceiver`: owns a 32 MiB RX UMEM + RX/fill rings, attempts to
  pre-populate the fill ring with all 8,192 frame offsets (the last enqueue fails because
  the ring holds 8,191), and `poll_and_dispatch()` dequeues up to `max_batch` frames,
  prefetches each frame, calls the handler directly on the UMEM address, and recycles
  frames.
- `SharedDmaLayout` uses three `PacketRingBuffer`s plus a 32 MiB frame region.

### 8.3 OUCH 5.0 Order Template

`execution::OuchEnterOrderMsg` (`src/core/execution/ouch_order_template.hpp`) is a
`#pragma pack(1)` 39-byte binary message:

| Field | Type | Notes |
| :--- | :--- | :--- |
| `type` | `char` | `'O'` Enter Order |
| `order_token` | `uint32_t` | Client order token |
| `buy_sell_indicator` | `char` | `'B'`/`'S'` |
| `shares` | `uint32_t` | Quantity |
| `stock` | `char[8]` | Space-padded symbol |
| `price` | `uint32_t` | Fixed-point price |
| `time_in_force` | `uint32_t` | Template default `0` (IOC); `99999` commonly Day |
| `firm` | `char[4]` | Firm identifier |
| `display` | `char` | `'Y'`/`'N'` |
| `capacity` | `char` | `'A'` Agency / `'P'` Principal |
| `intermarket_sweep` | `char` | `'N'`/`'Y'` |
| `minimum_quantity` | `uint32_t` | Min quantity |
| `cross_type` | `char` | `'N'` continuous / `'O'` open / `'C'` close |
| `customer_type` | `char` | `'R'` retail / `'N'` non-retail |

`OuchOrderTemplate::init(firm, symbol, capacity)` pre-fills the static fields, and
`format_order(destination, side, shares, price)` copies the template directly into the
target DMA frame, patches token/side/shares/price, and returns `39`.

### 8.4 Pre-Trade Risk (`FastRiskChecker`)

`risk::FastRiskChecker` (`src/core/risk/fast_risk_checker.hpp`) checks, in order:

1. `shares > max_order_qty` → `MAX_QTY_EXCEEDED` (default max 10,000 shares)
2. `(shares * price) / 10000 > max_order_notional` → `MAX_NOTIONAL_EXCEEDED`
   (default max $500,000)
3. Projected position (`current_position ± shares`, using `side == 'B'` as buy) outside
   `[-max_position, +max_position]` → `POSITION_LIMIT_EXCEEDED` (default 25,000)
4. If `bbo_ref_price > 0`, price outside `bbo_ref_price ± (bbo_ref_price *
   max_price_deviation_bps / 10000)` → `FAT_FINGER_PRICE` (default 500 bps = 5%)

`on_fill(side, shares)` updates `current_position_`. `max_orders_per_sec` and the token
bucket members (`last_token_tsc_`, `tokens_`, `tsc_cycles_per_token_`) are declared but
are not evaluated in `check_order`/updated in the current implementation.

### 8.5 `ZeroCopyOrderTransmitter`

`ZeroCopyOrderTransmitter` (`src/core/network/zero_copy_transmitter.hpp`) initializes a
32 MiB TX UMEM, `OuchOrderTemplate`, and `FastRiskChecker`. `send_order(side, shares,
price, bbo_ref_price)`:

1. Runs `FastRiskChecker::check_order`.
2. Selects the next TX UMEM frame slot (`(current_frame_idx_++ % 8192) * 4096`).
3. Formats the 39-byte OUCH message directly into that frame.
4. Enqueues a descriptor into `tx_ring_`; on success calls `risk_checker_.on_fill(...)`
   and returns `true`.

This path is instantiated by `full_tick_to_wire_benchmark`; the live `HFTEngine` loop does
not call it.

## 9. Concurrency, Ownership, and Process Model

- **Engine hot path:** single thread; all order book and strategy state is accessed
  without locks. The engine uses single-threaded object pools and atomic ring operations
  only where crossing the feeder/kernel boundary.
- **Feeder:** separate process communicating through POSIX shared memory (or UDP in
  network injection mode). It is meant to be pinned to a different CPU core than the
  engine.
- **Object pools:**
  - `SingleThreadedObjectPool<T, N>`: non-atomic intrusive free list, used by
    `OrderBookManager` and benchmarks.
  - `ObjectPool<T, N>`: lock-free stack using a `TaggedPtr` (pointer + 64-bit tag) to
    avoid ABA, used by the concurrent pool test. Both require
    `sizeof(T) >= sizeof(void*)` and pointer-compatible alignment.
- **Queues:**
  - `SPSCQueue<T, Capacity>`: power-of-two capacity, one reserved slot, acquire/release
    head/tail, batch push/pop.
  - `SPMCQueue<T, Capacity>`: single producer, multiple consumers via CAS on the head;
    exists in `queue.hpp` with a unit test not currently registered in CMake.
- **Signals:** `main.cpp` installs `SIGINT`/`SIGTERM` handlers that call
  `Strategy::request_stop()`. `market_feeder` uses a `volatile bool` running flag.
- **Main executable setup:** pins memory with `mlockall(MCL_CURRENT | MCL_FUTURE)` and
  pre-faults a 2 MiB stack buffer on Linux, pins the process if `--cpu` is given, builds
  a fixed list of 104 large-cap symbols, adds them to the whitelist, and creates
  `HFTEngine<SimpleMarketMaker>`.

## 10. Configuration Constants and Assumptions

From `src/core/config.hpp`:

| Constant | Value | Meaning |
| :--- | ---: | :--- |
| `MAX_ORDERS` | 4,000,000 | Global `Order` pool capacity |
| `MAX_PRICE_LEVELS` | 500,000 | Global `PriceLevel` pool capacity |
| `PRICE_WINDOW` | 1,000,000 | Per-book price index span (in ITCH price units) |
| `INDEX_SIZE` | 262,144 (`1 << 18`) | Order-reference hash table slots per book |
| `INDEX_MASK` | 262,143 | Hash index mask |
| `OFI_ALPHA` | 0.05 | OFI EMA decay (about 20-event lookback) |
| `ZSCORE_ALPHA` | 0.001 | Rolling mean/variance decay for OFI z-score |

Additional hard-coded assumptions in the code:

- Stock locates fit in `uint16_t` and cover `0..65535` arrays in `OrderBookManager`,
  `ITCHParser`, `PositionManager`, `VirtualMatcher`, and `SimpleMarketMaker`.
- Symbols are 8-byte space-padded strings; main's symbol list is padded by the strategy
  and manager.
- Order references are 64-bit, non-zero, and unique per live order.
- ITCH timestamps are 48-bit big-endian values loaded by reading 8 bytes and shifting.
- The engine parses messages from trusted input without length checks.
- The shared-memory layout assumes both processes are built with the same headers/padding
  and the same `UMEM_*` constants (native endianness, same architecture ABI).
- `OrderBookMemory` and pools are sized for a large-cap universe (~500 symbols) but every
  created book reserves a fixed 19.5 MiB structure regardless of actual depth.

## 11. Known Limitations and Caveats

These are properties of the current implementation, not necessarily intended design
goals:

1. **Simulated execution only in `hft_engine`.** `SimpleMarketMaker` trades through
   `VirtualMatcher`; there is no order gateway or exchange session in the main loop, and
   the shared-memory TX ring/OUCH transmitter are not connected to it.
2. **No historical backtester.** Replay through `market_feeder --file` drives the same
   online engine; there are no bar aggregations, reports, parameter sweeps, or dataset
   management.
3. **Input validation.** ITCH parsing and transport unwrapping trust lengths and
   fixed offsets; malformed input can cause out-of-bounds reads. Transport stripping
   assumes Ethernet + IPv4 + UDP with no VLAN/IP options.
4. **Parser coverage gaps.** `B` (Broken Trade) is parsed by `ITCHParser` but has no
   book dispatch handler and no trade callback; it is also omitted from the engine's
   `is_processable` table. `H` is not dispatched, and `T` is ignored. `C` (Order
   Executed With Price) is dispatched to `apply_cancel`, so it does not increment
   `total_volume_` and is not treated as a trade. `E` does not populate `price` in
   `Order`, yet `on_trade` is invoked for `E`; the callback therefore sees whatever
   `price` was left in the reused `current_order_` buffer by a previous message.
5. **Order-index behavior.** Fixed-size linear probing with no resize, no duplicate
   reference handling, and no probe bound (tracked in the repository's open issue
   tracker).
6. **Position/PnL logic.** The partial-close path in `Position::update_on_fill` is
   flagged by a pre-existing `strategy_test` assertion failure noted in
   `benchmarks/OPTIMIZATIONS.md`.
7. **Risk rate limiter.** `RiskLimits::max_orders_per_sec` and token-bucket state are not
   enforced yet.
8. **Memory footprint.** The 32 MiB UMEM in zero-copy benchmarks plus ~20 MiB per created
   order book and ~263 MiB of shared pools make this a memory-committed design; plan
   hugepages and `RLIMIT_MEMLOCK` accordingly.
9. **Platform support.** Linux x86_64 is the target for AF_XDP, POSIX shared memory, and
   low-latency tuning. Windows support exists in some memory/compiler helpers but the
   network/engine/feeder code is not portable as-is.
10. **AF_XDP setup.** No XDP redirect program is included; AF_XDP mode assumes the
    surrounding system/BPF loader steers packets into the XSK.
11. **Latency histogram resolution.** `LatencyHistogram` has direct 1 ns buckets up to
    99,999 ns and counts overflows separately; missing percentiles fall back to the
    observed maximum, so summaries of workloads with significant >100 µs latency are
    coarse.
12. **Shared-memory lifecycle.** The engine always unlinks/recreates the segment on
    startup, does not unlink on shutdown, and only `engine_ready` handshaking is used;
    `feeder_ready`, `should_stop`, `tx_ring`, and `total_tx_packets` are currently
    unused by the feeder/engine main flow.
13. **Synthetic feeder vs. whitelist.** `market_feeder`'s synthetic stream emits only
    Add Orders (`A`) for locate `1` and no Stock Directory (`R`) messages. The main
    `hft_engine` installs a non-empty whitelist, and the first `add_to_whitelist` call
    clears `ITCHParser`'s entire interest mask, so those locate-1 synthetic orders are
    dropped at parse time. `scripts/build_and_run.sh shm` uses this combination (and
    also waits a fixed 300 ms before launching the feeder, racing with segment creation).
    For a meaningful replay, feed a length-prefixed ITCH file that contains `R` messages
    for whitelisted symbols after the engine reports readiness.
