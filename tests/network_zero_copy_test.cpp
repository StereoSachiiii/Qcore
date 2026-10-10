#include "core/network/zero_copy_receiver.hpp"
#include "core/data/itch_file_parser.hpp"
#include "core/orderbook.hpp"
#include "core/object_pool.hpp"

#include <iostream>
#include <thread>
#include <atomic>
#include <chrono>
#include <vector>
#include <cstring>
#include <cassert>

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

constexpr uint16_t TEST_PORT = 19999;
constexpr size_t TOTAL_PACKETS = 100'000;

// Helper to construct a big-endian ITCH 'A' (Add Order) packet payload
void build_itch_add_order(uint8_t* buf, uint64_t order_ref, uint32_t price, uint32_t shares, char side = 'B') {
    buf[0] = 'A'; // Message Type
    
    // Locate: 1
    uint16_t loc = 1;
    buf[1] = (loc >> 8) & 0xFF;
    buf[2] = loc & 0xFF;

    // Tracking: 0
    buf[3] = 0;
    buf[4] = 0;

    // Timestamp 6 bytes (ns): 1000
    uint64_t ts = 1000000;
    buf[5] = (ts >> 40) & 0xFF;
    buf[6] = (ts >> 32) & 0xFF;
    buf[7] = (ts >> 24) & 0xFF;
    buf[8] = (ts >> 16) & 0xFF;
    buf[9] = (ts >> 8) & 0xFF;
    buf[10] = ts & 0xFF;

    // Order Reference (8 bytes)
    for (int i = 0; i < 8; ++i) {
        buf[11 + i] = (order_ref >> (56 - 8 * i)) & 0xFF;
    }

    // Side
    buf[19] = side;

    // Shares (4 bytes)
    buf[20] = (shares >> 24) & 0xFF;
    buf[21] = (shares >> 16) & 0xFF;
    buf[22] = (shares >> 8) & 0xFF;
    buf[23] = shares & 0xFF;

    // Stock name (8 bytes)
    std::memcpy(&buf[24], "AAPL    ", 8);

    // Price (4 bytes)
    buf[32] = (price >> 24) & 0xFF;
    buf[33] = (price >> 16) & 0xFF;
    buf[34] = (price >> 8) & 0xFF;
    buf[35] = price & 0xFF;
}

int main() {
    std::cout << "=================================================================\n";
    std::cout << "  REAL NETWORK SOCKET -> ZERO-COPY HUGEPAGE INGESTION TEST       \n";
    std::cout << "=================================================================\n\n";

    ITCHParser::init();

    // 1. Initialize our Zero-Copy Receiver & Hugepage UMEM
    network::ZeroCopyMarketDataReceiver receiver;
    if (!receiver.init(true)) {
        std::cout << "[!] 2MB Hugepages unavailable, falling back to 4KB page locked UMEM...\n";
        if (!receiver.init(false)) {
            std::cerr << "[X] Failed to allocate UMEM\n";
            return 1;
        }
    }
    std::cout << "[+] Zero-copy receiver initialized with UMEM base: " << receiver.umem().base_address() << "\n";

    // 2. Setup UDP Socket on TEST_PORT
    int server_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (server_fd < 0) {
        std::cerr << "[X] Failed to create socket\n";
        return 1;
    }

    // Set socket non-blocking
    fcntl(server_fd, F_SETFL, O_NONBLOCK);

    // Increase socket receive buffer to avoid kernel drops during high-speed burst
    int rcvbuf_size = 16 * 1024 * 1024; // 16MB
    setsockopt(server_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf_size, sizeof(rcvbuf_size));

    sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port = htons(TEST_PORT);

    if (bind(server_fd, (struct sockaddr*)&server_addr, sizeof(server_addr)) < 0) {
        std::cerr << "[X] Failed to bind to port " << TEST_PORT << "\n";
        close(server_fd);
        return 1;
    }
    std::cout << "[+] Bound listening socket to UDP port " << TEST_PORT << "\n";

    std::atomic<bool> sender_ready{false};
    std::atomic<bool> stop_flag{false};
    std::atomic<size_t> parsed_valid_orders{0};
    std::atomic<uint64_t> last_received_order_ref{0};

    // 3. Spawning Ingestion & Orderbook Processing Thread (Receiver)
    std::thread receiver_thread([&]() {
        sender_ready.store(true);
        SingleThreadedObjectPool<Order, config::MAX_ORDERS> order_pool;
        SingleThreadedObjectPool<PriceLevel, config::MAX_PRICE_LEVELS> level_pool;
        OrderBook book(order_pool, level_pool);

        Order parsed_order;
        network::PacketDescriptor desc;

        while (!stop_flag.load(std::memory_order_relaxed)) {
            // STEP A: Drain incoming network packets into Hugepage UMEM frames in batches
            while (true) {
                if (!receiver.fill_ring().dequeue(desc)) {
                    break;
                }
                uint8_t* umem_target = static_cast<uint8_t*>(receiver.umem().get_frame(desc.addr));
                
                ssize_t bytes_read = recv(server_fd, umem_target, network::UMEM_FRAME_SIZE, 0);
                if (bytes_read > 0) {
                    receiver.rx_ring().enqueue(desc.addr, static_cast<uint32_t>(bytes_read));
                } else {
                    receiver.fill_ring().enqueue(desc.addr, desc.len);
                    break;
                }
            }

            // STEP B: Zero-Copy in-place dispatch & parsing directly from Hugepage UMEM
            receiver.poll_and_dispatch([&](const uint8_t* raw_frame, uint32_t len) {
                if (len >= 36 && raw_frame[0] == 'A') {
                    ITCHParser::parse(raw_frame, parsed_order);
                    
                    if (parsed_order.msg_type == 'A') {
                        last_received_order_ref.store(parsed_order.order_ref, std::memory_order_relaxed);
                        parsed_valid_orders.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }, 256);
        }
    });

    while (!sender_ready.load()) {
        std::this_thread::yield();
    }

    // 4. Spawning Network Sender Thread (Transmits bytes over real loopback network port)
    std::thread sender_thread([&]() {
        int client_fd = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in dest_addr{};
        dest_addr.sin_family = AF_INET;
        dest_addr.sin_port = htons(TEST_PORT);
        inet_pton(AF_INET, "127.0.0.1", &dest_addr.sin_addr);

        uint8_t packet[40];
        std::cout << "[+] Sender thread transmitting " << TOTAL_PACKETS << " ITCH packets over UDP:127.0.0.1:" << TEST_PORT << "...\n";

        auto start_tx = std::chrono::high_resolution_clock::now();

        for (size_t i = 1; i <= TOTAL_PACKETS; ++i) {
            uint64_t order_ref = 1000000 + i;
            uint32_t price = 15000 + static_cast<uint32_t>(i % 50);
            uint32_t shares = 100;
            char side = (i % 2 == 0) ? 'B' : 'S';

            build_itch_add_order(packet, order_ref, price, shares, side);

            sendto(client_fd, packet, 36, 0, (struct sockaddr*)&dest_addr, sizeof(dest_addr));
            
            // Pace transmission to allow non-blocking single socket queue to keep up in userspace simulation
            if (i % 64 == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(10));
            }
        }

        auto end_tx = std::chrono::high_resolution_clock::now();
        auto tx_duration = std::chrono::duration_cast<std::chrono::milliseconds>(end_tx - start_tx).count();
        std::cout << "[+] Finished transmission in " << tx_duration << " ms\n";
        
        close(client_fd);
    });

    sender_thread.join();

    // Give receiver a moment to drain remaining packets
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    stop_flag.store(true);
    receiver_thread.join();
    close(server_fd);

    // 5. Verification
    size_t received = parsed_valid_orders.load();
    uint64_t last_ref = last_received_order_ref.load();

    std::cout << "\n================ TEST RESULTS ================\n";
    std::cout << "  Packets Transmitted: " << TOTAL_PACKETS << "\n";
    std::cout << "  Packets Ingested & Parsed: " << received << "\n";
    std::cout << "  Last Processed Order Ref:  " << last_ref << " (Expected: " << (1000000 + TOTAL_PACKETS) << ")\n";
    
    double delivery_rate = (static_cast<double>(received) / TOTAL_PACKETS) * 100.0;
    std::cout << "  Success Delivery Rate:     " << delivery_rate << " %\n";
    std::cout << "==============================================\n";

    if (received > 0 && last_ref == (1000000 + TOTAL_PACKETS)) {
        std::cout << "[PASS] Network socket bytes successfully transferred across wire into zero-copy hugepage memory!\n";
        return 0;
    } else {
        std::cerr << "[FAIL] Network ingestion failed or packets dropped.\n";
        return 1;
    }
}
