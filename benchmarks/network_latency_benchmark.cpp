#include "core/network/zero_copy_receiver.hpp"
#include "core/data/itch_file_parser.hpp"
#include "core/orderbook.hpp"
#include "core/object_pool.hpp"

#include <iostream>
#include <vector>
#include <thread>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <numeric>
#include <cstring>
#include <iomanip>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

#if defined(__linux__) || defined(__APPLE__)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#elif defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#endif

// Precision TSC (Time Stamp Counter) Reader
static inline uint64_t rdtsc_clock() {
#if defined(__x86_64__) || defined(_M_X64)
    unsigned int aux;
    return __rdtscp(&aux);
#else
    return std::chrono::steady_clock::now().time_since_epoch().count();
#endif
}

constexpr uint16_t BENCHMARK_PORT = 19998;
constexpr size_t NUM_SAMPLES = 200'000;
constexpr size_t WARMUP_SAMPLES = 10'000;

// Embed timestamp directly into the 6-byte ITCH timestamp field (bytes 5-10) for exact wire-to-book roundtrip timing
void pack_itch_with_tsc(uint8_t* buf, uint64_t order_ref, uint64_t tsc_timestamp) {
    buf[0] = 'A';
    // Locate: 1
    buf[1] = 0; buf[2] = 1;
    // Tracking: 0
    buf[3] = 0; buf[4] = 0;
    
    // Embed 48-bit TSC timestamp into the 6 bytes ITCH timestamp
    buf[5]  = (tsc_timestamp >> 40) & 0xFF;
    buf[6]  = (tsc_timestamp >> 32) & 0xFF;
    buf[7]  = (tsc_timestamp >> 24) & 0xFF;
    buf[8]  = (tsc_timestamp >> 16) & 0xFF;
    buf[9]  = (tsc_timestamp >> 8) & 0xFF;
    buf[10] = (tsc_timestamp) & 0xFF;

    // Order Reference
    for (int i = 0; i < 8; ++i) {
        buf[11 + i] = (order_ref >> (56 - 8 * i)) & 0xFF;
    }

    buf[19] = 'B'; // Buy
    // Shares: 100
    buf[20] = 0; buf[21] = 0; buf[22] = 0; buf[23] = 100;
    // Stock AAPL
    std::memcpy(&buf[24], "AAPL    ", 8);
    // Price: $150.00
    buf[32] = 0; buf[33] = 0; buf[34] = 0x3A; buf[35] = 0x98;
}

int main() {
    std::cout << "=================================================================\n";
    std::cout << "  NETWORK ZERO-COPY WIRE-TO-ORDERBOOK TICK-TO-TRADE LATENCY BENCHMARK \n";
    std::cout << "=================================================================\n\n";

    ITCHParser::init();

    // Calibrate TSC to Nanoseconds
    std::cout << "[+] Calibrating CPU Cycle Timer (RDTSC)... ";
    auto t0 = std::chrono::high_resolution_clock::now();
    uint64_t r0 = rdtsc_clock();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto t1 = std::chrono::high_resolution_clock::now();
    uint64_t r1 = rdtsc_clock();

    double ns_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    double cycles_per_ns = static_cast<double>(r1 - r0) / ns_elapsed;
    std::cout << cycles_per_ns << " GHz CPU equivalent\n";

    // Allocate Zero-Copy UMEM
    network::ZeroCopyMarketDataReceiver receiver;
    if (!receiver.init(true)) {
        receiver.init(false);
    }

    int server_fd = socket(AF_INET, SOCK_DGRAM, 0);
    fcntl(server_fd, F_SETFL, O_NONBLOCK);
    int rcvbuf_size = 32 * 1024 * 1024;
    setsockopt(server_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf_size, sizeof(rcvbuf_size));

    sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port = htons(BENCHMARK_PORT);
    bind(server_fd, (struct sockaddr*)&server_addr, sizeof(server_addr));

    std::vector<double> latencies_ns;
    latencies_ns.reserve(NUM_SAMPLES);

    std::atomic<bool> receiver_ready{false};
    std::atomic<bool> benchmark_done{false};

    // Receiver Worker (Ingestion + In-place Parse + Orderbook Engine Mutation)
    std::thread receiver_thread([&]() {
        SingleThreadedObjectPool<Order, config::MAX_ORDERS> order_pool;
        SingleThreadedObjectPool<PriceLevel, config::MAX_PRICE_LEVELS> level_pool;
        OrderBook book(order_pool, level_pool);

        Order parsed_order;
        network::PacketDescriptor desc;
        receiver_ready.store(true);

        size_t samples_collected = 0;

        while (!benchmark_done.load(std::memory_order_relaxed)) {
            while (receiver.fill_ring().dequeue(desc)) {
                uint8_t* target = static_cast<uint8_t*>(receiver.umem().get_frame(desc.addr));
                ssize_t bytes_read = recv(server_fd, target, network::UMEM_FRAME_SIZE, 0);
                if (bytes_read > 0) {
                    receiver.rx_ring().enqueue(desc.addr, static_cast<uint32_t>(bytes_read));
                } else {
                    receiver.fill_ring().enqueue(desc.addr, desc.len);
                    break;
                }
            }

            // In-place zero-copy dispatch directly into the hot orderbook
            receiver.poll_and_dispatch([&](const uint8_t* raw_frame, uint32_t len) {
                uint64_t rx_tsc = rdtsc_clock();
                
                if (len >= 36 && raw_frame[0] == 'A') {
                    // Extract transmission timestamp directly from wire frame
                    uint64_t tx_tsc = (uint64_t(raw_frame[5]) << 40) |
                                      (uint64_t(raw_frame[6]) << 32) |
                                      (uint64_t(raw_frame[7]) << 24) |
                                      (uint64_t(raw_frame[8]) << 16) |
                                      (uint64_t(raw_frame[9]) << 8)  |
                                      uint64_t(raw_frame[10]);

                    ITCHParser::parse(raw_frame, parsed_order);
                    
                    // Direct orderbook update (apply_add)
                    book.apply_add(parsed_order.order_ref, 
                                   parsed_order.side, 
                                   parsed_order.price, 
                                   parsed_order.shares, 
                                   parsed_order.stock_locate, 
                                   parsed_order.timestamp_ns);

                    if (rx_tsc > tx_tsc) {
                        double lat_ns = (rx_tsc - tx_tsc) / cycles_per_ns;
                        if (samples_collected >= WARMUP_SAMPLES && latencies_ns.size() < NUM_SAMPLES) {
                            latencies_ns.push_back(lat_ns);
                        }
                        samples_collected++;
                    }
                }
            }, 128);
        }
    });

    while (!receiver_ready.load()) {
        std::this_thread::yield();
    }

    // Sender Thread: Transmits wire packets with precise TSC hardware clocks
    std::thread sender_thread([&]() {
        int client_fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in dest_addr{};
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(BENCHMARK_PORT);
        inet_pton(AF_INET, "127.0.0.1", &dest_addr.sin_addr);

        uint8_t packet[40];
        std::cout << "[+] Sending " << (NUM_SAMPLES + WARMUP_SAMPLES) << " timestamped market data packets...\n";

        for (size_t i = 1; i <= (NUM_SAMPLES + WARMUP_SAMPLES); ++i) {
            uint64_t tx_tsc = rdtsc_clock();
            pack_itch_with_tsc(packet, 5000000 + i, tx_tsc);
            sendto(client_fd, packet, 36, 0, (struct sockaddr*)&dest_addr, sizeof(dest_addr));

            // Micro-delay between ticks to model realistic exchange tick spacing
            for (int spin = 0; spin < 500; ++spin) {
#if defined(__x86_64__) || defined(_M_X64)
                _mm_pause();
#endif
            }
        }

        close(client_fd);
    });

    sender_thread.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    benchmark_done.store(true);
    receiver_thread.join();
    close(server_fd);

    if (latencies_ns.empty()) {
        std::cerr << "[X] No samples collected.\n";
        return 1;
    }

    // Percentile & Distribution Statistics
    std::sort(latencies_ns.begin(), latencies_ns.end());

    double sum = std::accumulate(latencies_ns.begin(), latencies_ns.end(), 0.0);
    double avg = sum / latencies_ns.size();
    double min_lat = latencies_ns.front();
    double max_lat = latencies_ns.back();
    double p50 = latencies_ns[static_cast<size_t>(latencies_ns.size() * 0.50)];
    double p90 = latencies_ns[static_cast<size_t>(latencies_ns.size() * 0.90)];
    double p99 = latencies_ns[static_cast<size_t>(latencies_ns.size() * 0.99)];
    double p99_9 = latencies_ns[static_cast<size_t>(latencies_ns.size() * 0.999)];

    std::cout << "\n================ LATENCY DISTRIBUTION (RDTSC Nanoseconds) ================\n";
    std::cout << std::fixed << std::setprecision(2);
    std::cout << "  Samples Measured: " << latencies_ns.size() << "\n";
    std::cout << "  ---------------------------------------------------\n";
    std::cout << "  Minimum Latency:  " << std::setw(8) << min_lat << " ns\n";
    std::cout << "  Median (p50):     " << std::setw(8) << p50     << " ns\n";
    std::cout << "  Average:          " << std::setw(8) << avg     << " ns\n";
    std::cout << "  90th %ile (p90):  " << std::setw(8) << p90     << " ns\n";
    std::cout << "  99th %ile (p99):  " << std::setw(8) << p99     << " ns\n";
    std::cout << "  99.9th %ile:      " << std::setw(8) << p99_9   << " ns\n";
    std::cout << "  Max Spike:        " << std::setw(8) << max_lat << " ns\n";
    std::cout << "==========================================================================\n";

    return 0;
}
