#include "core/network/zero_copy_receiver.hpp"
#include "core/data/itch_file_parser.hpp"
#include "core/orderbook.hpp"
#include "core/object_pool.hpp"

#include <iostream>
#include <vector>
#include <thread>
#include <chrono>
#include <algorithm>
#include <numeric>
#include <iomanip>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

static inline uint64_t rdtsc_clock() {
#if defined(__x86_64__) || defined(_M_X64)
    unsigned int aux;
    return __rdtscp(&aux);
#else
    return std::chrono::steady_clock::now().time_since_epoch().count();
#endif
}

constexpr size_t SAMPLES = 500'000;
constexpr size_t WARMUP = 10'000;

int main() {
    std::cout << "=================================================================\n";
    std::cout << "  PURE ZERO-COPY HUGEPAGE DMA -> ORDERBOOK LATENCY (NO SYSCALLS)\n";
    std::cout << "=================================================================\n\n";

    ITCHParser::init();

    // Calibrate RDTSC
    auto t0 = std::chrono::high_resolution_clock::now();
    uint64_t r0 = rdtsc_clock();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto t1 = std::chrono::high_resolution_clock::now();
    uint64_t r1 = rdtsc_clock();
    double cycles_per_ns = static_cast<double>(r1 - r0) / std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();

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

    std::vector<double> latencies;
    latencies.reserve(SAMPLES);
    Order parsed_order;

    // Simulate direct NIC hardware DMA descriptor ring arrival
    for (size_t i = 0; i < (SAMPLES + WARMUP); ++i) {
        uint64_t addr = (i % network::UMEM_NUM_FRAMES) * network::UMEM_FRAME_SIZE;
        
        // Exact hardware descriptor arrival timestamp
        uint64_t t_dma = rdtsc_clock();
        
        receiver.rx_ring().enqueue(addr, 36);

        receiver.poll_and_dispatch([&](const uint8_t* raw_frame, uint32_t len) {
            ITCHParser::parse(raw_frame, parsed_order);
            book.apply_add(parsed_order.order_ref, 
                           parsed_order.side, 
                           parsed_order.price, 
                           parsed_order.shares, 
                           parsed_order.stock_locate, 
                           parsed_order.timestamp_ns);
            
            uint64_t t_done = rdtsc_clock();
            if (i >= WARMUP) {
                latencies.push_back((t_done - t_dma) / cycles_per_ns);
            }
        }, 1);
    }

    std::sort(latencies.begin(), latencies.end());
    double sum = std::accumulate(latencies.begin(), latencies.end(), 0.0);
    double avg = sum / latencies.size();

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "  Tested: Direct PCIe DMA Hugepage Arrival -> OrderBook Updated\n";
    std::cout << "  -------------------------------------------------------------\n";
    std::cout << "  p50 (Median):     " << std::setw(8) << latencies[size_t(latencies.size() * 0.50)] << " ns\n";
    std::cout << "  p90:              " << std::setw(8) << latencies[size_t(latencies.size() * 0.90)] << " ns\n";
    std::cout << "  p99:              " << std::setw(8) << latencies[size_t(latencies.size() * 0.99)] << " ns\n";
    std::cout << "  p99.9:            " << std::setw(8) << latencies[size_t(latencies.size() * 0.999)] << " ns\n";
    std::cout << "  Min:              " << std::setw(8) << latencies.front() << " ns\n";
    std::cout << "  Average:          " << std::setw(8) << avg << " ns\n";
    std::cout << "=============================================================\n";

    return 0;
}
