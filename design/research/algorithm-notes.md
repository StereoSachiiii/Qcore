# Algorithm notes and deterministic checks

This note keeps the algorithmic parameters and verified examples from the original research. Normative requirements are in [requirements.md](../requirements.md). Implementation rationale is in [architecture.md](../architecture.md).

## Flat price ladder

`OrderBook` keeps two contiguous sorted arrays of 16-byte `{price_ticks, PriceLevel*}` entries. Bids sort ascending and asks sort descending. The best price is at `back()`.

- Best bid, best ask, insert at top, and delete at top run in O(1) at the tail.
- Scans across the top 8 to 16 levels stay in L1 cache.
- Deeper levels use binary search over contiguous entries.
- Prices are signed 64-bit ticks. The structure covers the ITCH range from $0.0001 to $200,000.0000 with no recentering.

For 500 symbols this replaces sparse pointer arrays with 56.27 MiB of modeled steady-state memory.

## Multi-level OFI

`OfiSignalEngine` caches the top K = 5 price and quantity levels per side. It updates on any mutation that touches levels 1 through K: quantity changes at an unchanged price, level disappearance, cancel, and delete. Missing levels use a sentinel.

Normalized geometric weights for K = 5 are `[0.516129, 0.258065, 0.129032, 0.064516, 0.032258]`.

Verified cases:

| Change | Expected OFI |
| --- | ---: |
| Add 300 shares at an unchanged L1 bid | +154.8387 |
| Delete a 300-share L3 bid, depth 3 to 2 | -38.7097 |
| Delete a 300-share L3 ask | +38.7097 |

The legacy implementation returned 0 for the first case because best prices did not change.

## Portfolio ledger

`PortfolioLedger` stores per-symbol `net_qty` as `int64_t`, `cost_basis_ticks` as `__int128` share-ticks, and `realized_pnl_ticks` as `__int128` share-ticks inside a 64-byte `PositionRecord`. A signed fill quantity is positive for buys and negative for sells.

Opening or increasing a position updates net quantity and adds signed fill value to cost basis. Closing all or part of a position realizes PnL from the difference between fill price and average entry price in integer ticks. A reversal closes the old position and opens the new one in one operation.

Verified cases with ITCH ticks:

| Sequence | Net quantity | Average price | Realized PnL |
| --- | ---: | --- | ---: |
| Buy 100 at $150.00, sell 50 at $155.00 | +50 | $150.0000 | $250.00 |
| Buy 100 at $150.00, sell 150 at $155.00 | -50 | $155.0000 | $500.00 |

When the mid price changes, unrealized PnL updates in O(1) by subtracting the cached symbol delta. No tick allocates memory or mutates the book during a read.

## Queue models

`SimulatedExchange` uses separate feed-arrival and order-entry latencies.

- `L3FifoQueueModel` keeps exact FIFO queues for market-feed and simulated orders at each level. Cancels remove by ID. Quantity reductions keep priority. Quantity increases or price changes move the order to the tail. A market-feed execution fills simulated orders ahead of the matched market order. An opposing best-quote move fills crossed resting orders.
- `RiskAdverseQueueModel` starts queue position at level depth, advances only on trades, and clamps depth drops. It gives a conservative fill lower bound.
- `ProbQueueModel` attributes depth reductions that are not trades between queue front and back with a power or logarithmic curve. It tracks cumulative trades between depth snapshots and subtracts them to avoid double counting.

## Token bucket

`TokenBucketLimiter` stores `tokens_scaled` in fixed point scaled by `1 << 16` and the last timestamp. On each check:

```text
elapsed = now - last_ts
refill = elapsed * rate_per_ns_scaled
tokens_scaled = min(burst_cap_scaled, tokens_scaled + refill)
last_ts = now
reject if tokens_scaled < (1 << 16)
```

The arithmetic uses integer multiplication, subtraction, and shifts. The timestamp comes from the pipeline clock, not a direct `__rdtscp` call, so the limiter behaves the same in backtest and live runs.
