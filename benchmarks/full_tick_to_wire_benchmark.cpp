#include "core/network/zero_copy_receiver.hpp"
#include "core/network/zero_copy_transmitter.hpp"
#include "core/data/itch_file_parser.hpp"
#include "core/orderbook.hpp"
#include "core/object_pool.hpp"
#include "core/metrics/latency_harness.hpp"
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

    network::ZeroCopyMarketDataReceiver rx_engine;
    rx_engine.init(true);

    network::ZeroCopyOrderTransmitter tx_engine;
    tx_engine.init("PROP", "AAPL", true);
    risk::RiskLimits limits;
    limits.max_position = 100'000'000;
    limits.max_order_notional = 100'000'000;
    tx_engine.set_risk_limits(limits);

    // Pre-populate hugepage frames with realistic ITCH packets
    for (size_t i = 0; i < network::UMEM_NUM_FRAMES; ++i) {
        uint8_t* p = static_cast<uint8_t*>(rx_engine.umem().get_frame(i * network::UMEM_FRAME_SIZE));
        p[0] = 'A';
        *reinterpret_cast<uint16_t*>(&p[1]) = 1;
        *reinterpret_cast<uint64_t*>(&p[11]) = 1000000 + i;
        p[19] = (i % 2 == 0) ? 'B' : 'S';
        *reinterpret_cast<uint32_t*>(&p[20]) = 100;
        *reinterpret_cast<uint32_t*>(&p[32]) = 15000 + (i % 50);
    }

    metrics::LatencyHistogram<100'000'000> full_tick_to_wire_histogram;
    Order parsed_order;

    for (size_t i = 0; i < (SAMPLES + WARMUP); ++i) {
        uint64_t addr = (i % network::UMEM_NUM_FRAMES) * network::UMEM_FRAME_SIZE;
        
        // 1. Hardware Wire Arrival Timestamp
        uint64_t t_wire = metrics::TscClock::now_cycles();
        
        rx_engine.rx_ring().enqueue(addr, 36);

        rx_engine.poll_and_dispatch([&](const uint8_t* raw_frame, uint32_t len) {
            // 2. In-place Parse
            ITCHParser::parse(raw_frame, parsed_order);

            // 3. Book Update
            book.apply_add(parsed_order.order_ref, 
                           parsed_order.side, 
                           parsed_order.price, 
                           parsed_order.shares, 
                           parsed_order.stock_locate, 
                           parsed_order.timestamp_ns);

            // 4. Strategy Signal Trigger (e.g. crossing quote)
            uint32_t best_bid = static_cast<uint32_t>(book.best_bid());
            
            // 5. Pre-Trade Risk -> OUCH Packet Format -> TX Ring Submit
            bool sent = tx_engine.send_order('B', 100, best_bid, best_bid);

            // 6. Packet on Wire (Ready for NIC DMA transmission)
            uint64_t t_wire_egress = metrics::TscClock::now_cycles();

            // Simulate hardware NIC draining TX descriptor
            network::PacketDescriptor tx_desc;
            tx_engine.tx_ring().dequeue(tx_desc);

            if (i >= WARMUP && sent) {
                full_tick_to_wire_histogram.record_cycles(t_wire, t_wire_egress);
            }
        }, 1);
    }

    full_tick_to_wire_histogram.print("FULL TICK-TO-WIRE (NIC DMA In -> Book -> Risk -> OUCH Frame -> NIC TX Ring)");

    return 0;
}
