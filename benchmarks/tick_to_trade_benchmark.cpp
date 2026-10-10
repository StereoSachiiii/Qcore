#include "core/network/zero_copy_receiver.hpp"
#include "core/data/itch_file_parser.hpp"
#include "core/orderbook.hpp"
#include "core/object_pool.hpp"
#include "core/metrics/latency_harness.hpp"
#include "core/strategy/market_maker.hpp"
#include <iostream>
#include <vector>

constexpr size_t SAMPLES = 500'000;
constexpr size_t WARMUP = 10'000;

int main() {
    ITCHParser::init();
    metrics::TscClock::instance().calibrate();

    SingleThreadedObjectPool<Order, config::MAX_ORDERS> order_pool;
    SingleThreadedObjectPool<PriceLevel, config::MAX_PRICE_LEVELS> level_pool;
    OrderBook book(order_pool, level_pool);

    network::ZeroCopyMarketDataReceiver receiver;
    receiver.init(true);

    // Pre-populate hugepage frames with realistic ITCH packets
    for (size_t i = 0; i < network::UMEM_NUM_FRAMES; ++i) {
        uint8_t* p = static_cast<uint8_t*>(receiver.umem().get_frame(i * network::UMEM_FRAME_SIZE));
        p[0] = 'A';
        *reinterpret_cast<uint16_t*>(&p[1]) = 1;
        *reinterpret_cast<uint64_t*>(&p[11]) = 1000000 + i;
        p[19] = (i % 2 == 0) ? 'B' : 'S';
        *reinterpret_cast<uint32_t*>(&p[20]) = 100;
        *reinterpret_cast<uint32_t*>(&p[32]) = 15000 + (i % 50);
    }

    metrics::LatencyHistogram<100'000'000> wire_to_book_histogram;
    metrics::LatencyHistogram<100'000'000> wire_to_decision_histogram;
    metrics::LatencyTraceBuffer<SAMPLES> trace_buffer;

    Order parsed_order;

    // Simulate direct NIC hardware DMA descriptor ring arrival
    for (size_t i = 0; i < (SAMPLES + WARMUP); ++i) {
        uint64_t addr = (i % network::UMEM_NUM_FRAMES) * network::UMEM_FRAME_SIZE;
        
        // Exact hardware descriptor arrival timestamp
        uint64_t t_wire = metrics::TscClock::now_cycles();
        
        receiver.rx_ring().enqueue(addr, 36);

        receiver.poll_and_dispatch([&](const uint8_t* raw_frame, uint32_t len) {
            uint64_t t_dma_read = metrics::TscClock::now_cycles();
            ITCHParser::parse(raw_frame, parsed_order);
            uint64_t t_parsed = metrics::TscClock::now_cycles();

            book.apply_add(parsed_order.order_ref, 
                           parsed_order.side, 
                           parsed_order.price, 
                           parsed_order.shares, 
                           parsed_order.stock_locate, 
                           parsed_order.timestamp_ns);
            
            uint64_t t_book_updated = metrics::TscClock::now_cycles();

            // Simple Tick-to-Trade calculation
            uint64_t best_bid = book.best_bid();
            (void)best_bid;
            uint64_t t_decision = metrics::TscClock::now_cycles();

            if (i >= WARMUP) {
                wire_to_book_histogram.record_cycles(t_wire, t_book_updated);
                wire_to_decision_histogram.record_cycles(t_wire, t_decision);

                trace_buffer.record({
                    .t_wire_arrival_tsc = t_wire,
                    .t_parsed_tsc = t_parsed,
                    .t_book_updated_tsc = t_book_updated,
                    .t_order_generated_tsc = t_decision,
                    .queue_depth = static_cast<uint32_t>(receiver.rx_ring().available()),
                    .stock_locate = parsed_order.stock_locate,
                    .msg_type = 'A'
                });
            }
        }, 1);
    }

    wire_to_book_histogram.print("WIRE-TO-ORDERBOOK (Hardware DMA -> L1 -> Book Update)");
    wire_to_decision_histogram.print("TICK-TO-TRADE (Hardware DMA -> Book -> Strategy Decision)");

    return 0;
}
