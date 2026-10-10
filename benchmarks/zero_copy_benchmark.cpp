#include "core/network/zero_copy_receiver.hpp"
#include "core/network/hugepage_memory.hpp"
#include "core/orderbook.hpp"
#include "core/data/itch_file_parser.hpp"
#include "core/object_pool.hpp"
#include <iostream>
#include <chrono>
#include <vector>
#include <thread>
#include <atomic>

int main() {
    std::cout << "=================================================================\n";
    std::cout << "  ZERO-COPY HUGEPAGE KERNEL-BYPASS MARKET DATA INGESTION BENCHMARK\n";
    std::cout << "=================================================================\n\n";

    ITCHParser::init();

    SingleThreadedObjectPool<Order, config::MAX_ORDERS> order_pool;
    SingleThreadedObjectPool<PriceLevel, config::MAX_PRICE_LEVELS> level_pool;
    OrderBook book(order_pool, level_pool);

    network::ZeroCopyMarketDataReceiver receiver;
    if (!receiver.init(true)) {
        std::cerr << "Failed to allocate hugepage UMEM ring. Trying standard allocation...\n";
        if (!receiver.init(false)) {
            std::cerr << "Fatal: Failed to initialize receiver memory.\n";
            return 1;
        }
    }

    std::cout << "[+] Hugepage zero-copy UMEM mapped at: " << receiver.umem().base_address() 
              << " (" << (network::UMEM_TOTAL_SIZE / (1024 * 1024)) << " MB)\n";

    const size_t total_messages = 5'000'000;
    Order parsed_order;

    // Simulate DMA packets landing into UMEM frames
    std::cout << "[+] Simulating NIC hardware DMA direct-to-hugepage writes...\n";
    
    // Create synthetic ITCH Add Order packet
    alignas(64) uint8_t sample_itch_packet[40] = { 0 };
    sample_itch_packet[0] = 'A'; // Add Order
    *reinterpret_cast<uint16_t*>(&sample_itch_packet[1]) = 1; // Stock locate
    *reinterpret_cast<uint64_t*>(&sample_itch_packet[11]) = 100001; // Order ref
    sample_itch_packet[19] = 'B'; // Buy
    *reinterpret_cast<uint32_t*>(&sample_itch_packet[20]) = 100; // Shares
    *reinterpret_cast<uint32_t*>(&sample_itch_packet[32]) = 50000; // Price

    // Populate the simulated NIC DMA frames
    for (size_t i = 0; i < network::UMEM_NUM_FRAMES; ++i) {
        uint8_t* frame_ptr = static_cast<uint8_t*>(receiver.umem().get_frame(i * network::UMEM_FRAME_SIZE));
        std::memcpy(frame_ptr, sample_itch_packet, sizeof(sample_itch_packet));
    }

    std::cout << "[+] Starting Zero-Copy Ingest & Parse Benchmark (" << total_messages << " msgs)...\n";

    auto start = std::chrono::high_resolution_clock::now();
    size_t processed_count = 0;

    while (processed_count < total_messages) {
        // Enqueue simulated batch from NIC DMA ring
        size_t batch = std::min(size_t(64), total_messages - processed_count);
        for (size_t b = 0; b < batch; ++b) {
            uint64_t addr = ((processed_count + b) % network::UMEM_NUM_FRAMES) * network::UMEM_FRAME_SIZE;
            receiver.rx_ring().enqueue(addr, sizeof(sample_itch_packet));
        }

        // Hot poller: Zero-copy in-place parse & orderbook event handling
        size_t dispatched = receiver.poll_and_dispatch([&](const uint8_t* dma_frame, uint32_t len) {
            ITCHParser::parse(dma_frame, parsed_order);
            // In a live system, this mutates the order book directly
        }, batch);

        processed_count += dispatched;
    }

    auto end = std::chrono::high_resolution_clock::now();
    auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();

    double avg_latency_ns = static_cast<double>(elapsed_ns) / total_messages;
    double throughput_mops = (static_cast<double>(total_messages) / (elapsed_ns / 1e9)) / 1e6;

    std::cout << "\n================ BENCHMARK RESULTS ================\n";
    std::cout << "  Total Processed: " << total_messages << " msgs\n";
    std::cout << "  Total Time:      " << (elapsed_ns / 1e6) << " ms\n";
    std::cout << "  Avg Latency:     " << avg_latency_ns << " ns/msg\n";
    std::cout << "  Throughput:      " << throughput_mops << " Million msgs/sec\n";
    std::cout << "====================================================\n";

    return 0;
}
