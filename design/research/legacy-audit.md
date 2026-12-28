# Legacy hft-engine audit

This document records the measured problems in the legacy `hft-engine` that QuantCore replaces. Numbers come from the current source tree and the historical benchmark notes in [BENCHMARK_LOGS.md](../../BENCHMARK_LOGS.md) and [benchmarks/OPTIMIZATIONS.md](../../benchmarks/OPTIMIZATIONS.md).

## Memory geometry

Every active `OrderBook` allocates one `OrderBookMemory` block of 20,459,520 bytes, or 19.51 MiB, regardless of book depth. The block contains two 262,144-slot SoA hash arrays totaling 4.00 MiB, two 1,000,000-entry `PriceLevel*` tables totaling 15.26 MiB, two 4 KiB padding regions, and two four-level `HierarchicalBitset` maps totaling about 248 KiB. The padding regions are alignment gaps, not protected guard pages.

`OrderBookManager` also preallocates a 4,000,000-slot `Order` pool of 244.14 MiB and a 500,000-slot `PriceLevel` pool of 19.07 MiB. That adds 263.21 MiB before the first packet arrives.

| Universe | Committed memory | Ratio to 12 MiB L3 cache | 2 MiB hugepages |
| --- | ---: | ---: | ---: |
| 104 hardcoded symbols | 2,292.43 MiB | 191.0 | 1,147 |
| 500 large-cap symbols | 10,019.07 MiB | 834.9 | 5,010 |

The QuantCore model replaces per-book sparse arrays with shard pools, one shared `FlatOrderMap`, and flat price ladders. The modeled steady-state footprint is 3.26 MiB for 104 symbols with 10,000 live orders, 2,000 active levels, and 32,768 map slots, or 25.28 MiB for 104 symbols with 200,000 live orders and 524,288 map slots, or 56.27 MiB for 500 symbols with 500,000 live orders and 1,048,576 map slots. The 500-symbol model fits in 29 hugepages of 2 MiB each. These are steady-state equity models, not worst-case options-chain bounds.

## Defect register

| ID | Severity | Legacy files | Failure mechanism | Requirements |
| --- | --- | --- | --- | --- |
| DEF-01 | Critical | `strategy_types.hpp`, `pnl_tracker.hpp`, `position_manager.hpp` | `Position::update_on_fill` adds the closing quantity in the fill direction. Selling 50 against a long 100 produces `net_qty = -100` instead of `+50`, and `strategy_test` fails. `PnLTracker` divides by `10000.0` while tests pass dollar floats, performs `const_cast` book creation during reads, and allocates a `std::vector` per tick. | FR-017, FR-018, NFR-004 |
| DEF-02 | Critical | `orderbook.hpp` | `base_price_ = first_price - PRICE_WINDOW / 2` uses unsigned arithmetic. Any price below $50.00 underflows `base_price_`, and prices outside the fixed $100 span are dropped without recentering. | FR-009, FR-010 |
| DEF-03 | Critical | `itch_file_parser.hpp`, `engine.hpp`, `order_book_manager.hpp` | No length checks before field reads. `E` does not set `price`, so `on_trade` uses stale state. `C` routes to `apply_cancel`, skipping volume and trade callbacks. `Q` reads shares and price at offsets 20 and 32 instead of 11 and 27. `H` returns false. `B` is absent from `is_processable` and dispatch. | FR-005, FR-006, FR-008 |
| DEF-04 | Critical | `ouch_order_template.hpp`, `zero_copy_transmitter.hpp` | `OuchEnterOrderMsg` is 39 bytes in host little-endian with a 4-byte price and 4-byte integer TIF. NASDAQ OUCH 5.0 `O` is 47 fixed bytes plus TLV in big-endian with an 8-byte price, 1-byte alpha TIF, and 14-byte `ClOrdID` over SoupBinTCP 4.1. | FR-007, FR-015 |
| DEF-05 | Critical | `fast_risk_checker.hpp`, `zero_copy_transmitter.hpp` | The token bucket fields and `max_orders_per_sec` exist but `RATE_LIMIT_EXCEEDED` is never returned. `send_order` calls `on_fill` when it enqueues to the TX ring instead of when an execution report arrives, mixing pending and filled exposure. | FR-013, FR-014, FR-015 |
| DEF-06 | High | `orderbook.hpp` `update_ofi` | OFI returns early when best bid and ask prices do not change. Adding 300 shares at an unchanged best bid yields delta 0 instead of the Cont-Kukanov-Stoikov impulse. | FR-012 |
| DEF-07 | High | `orderbook.hpp` hash index | The 262,144-slot open-addressed table has no duplicate-key guard, load cap, or probe bound. A full table can loop forever, and key 0 is reserved as the empty sentinel. | FR-002, FR-010 |
| DEF-08 | High | `queue.hpp`, `shared_dma_channel.hpp`, `af_xdp_socket.hpp`, `object_pool.hpp` | `SPSCQueue` lacks `alignas(64)` on the buffer and cached indices. Pools use deprecated `std::aligned_storage_t`. The SHM feeder ignores `fill_ring`, uses `volatile bool` for shutdown, and races startup with a 300 ms sleep. AF_XDP has no bundled XSKMAP redirect program and no TX wakeup or completion loop. | FR-001, FR-003, FR-021, FR-022 |
| DEF-09 | High | `engine.hpp`, `itch_file_parser.hpp`, `order_book_manager.hpp` | Static `interest_mask_` and `dispatch_` block multiple instances in one process. Transport stripping ignores 802.1Q VLAN tags, IPv4 options, and multi-message MoldUDP64 datagrams. | FR-005, FR-008, FR-011, NFR-010 |
| DEF-10 | High | `benchmarks/*.cpp`, `latency_harness.hpp` | Benchmarks write synthetic ITCH integers in host little-endian while the parser reads big-endian. A $100.00 value decodes as $107,807.1040 and triggers silent drops. `LatencyHistogram` ignores `MaxNs`, counts values at or above 100 microseconds into an unprinted overflow counter, and omits Coordinated Omission correction. README quotes 2.2 ns/msg for a log that records 22.87 ns/msg. | FR-026, NFR-015 |
| DEF-11 | Medium | `market_maker.hpp`, `virtual_matcher.hpp` | `SimpleMarketMaker` prints to stdout on the hot path and calls allocating `get_pnl()` per tick. `VirtualMatcher` has no feed or order latency models and no trade or cancel queue attribution. | FR-019, FR-020, NFR-004 |
| DEF-12 | Medium | `CMakeLists.txt`, `scripts/build_and_tune.sh`, README | Debug builds receive `-O3 -flto -march=native`. There is no CTest registration. Release drops `assert`. `build_and_tune.sh` enables `PGO_USE` without generating profile data. The README misstates the logged parse latency by a factor of ten. | FR-027, NFR-013, NFR-014 |

## Historical benchmark audit

The historical full-system parse and book benchmark improved from 40.50 ns/msg to 28.91 ns/msg with lookahead prefetch, then to 13.11 ns/msg after the SoA and switch changes on an Intel Core i5-11400H with GCC 15.2.0. Those numbers still do not measure production tick-to-wire latency for four reasons:

1. The synthetic ITCH benchmarks store integers in the wrong byte order, so the parser drops or misreads messages.
2. `full_system_benchmark` runs `NoOpStrategy` without networking, `tick_to_trade_benchmark` replaces `SimpleMarketMaker` with a single `best_bid()` read, and `full_tick_to_wire_benchmark` writes a host-endian 39-byte struct into a software ring without AF_XDP, SoupBinTCP, or rate limiting.
3. `LatencyHistogram` drops samples at or above 100 microseconds into an unprinted overflow counter and does not correct for Coordinated Omission.
4. Documentation drifted: the root README claims about 2.2 ns/msg for zero-copy parsing while the log records 22.87 ns/msg at 43.72M msg/s, and older notes reference a 2^20 index instead of the current 2^18 table.

QuantCore benchmarks use real big-endian ITCH packets, the active risk gate and strategy, HdrHistogram with overflow counts, and the six gates in [verification-gates.md](verification-gates.md).
