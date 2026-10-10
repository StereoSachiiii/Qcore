#include "../core/network/shared_dma_channel.hpp"
#include "../core/utils/compiler.hpp"
#include <iostream>
#include <fstream>
#include <vector>
#include <chrono>
#include <thread>
#include <csignal>
#include <cstring>
#include <cstdint>
#include <iomanip>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#if defined(__linux__) || defined(__APPLE__)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#endif

static volatile bool g_running = true;
static void handle_signal(int) {
    g_running = false;
}

// Generate realistic ITCH 5.0 Add Order message ('A')
static inline void generate_synthetic_itch(uint8_t* buf, uint64_t ref, uint32_t price, uint32_t shares, char side = 'B') {
    buf[0] = 'A'; // Type
    buf[1] = 0; buf[2] = 1; // Locate: 1
    buf[3] = 0; buf[4] = 0; // Tracking
    // Timestamp (6 bytes)
    uint64_t ts = 1000000 + ref;
    buf[5]  = (ts >> 40) & 0xFF;
    buf[6]  = (ts >> 32) & 0xFF;
    buf[7]  = (ts >> 24) & 0xFF;
    buf[8]  = (ts >> 16) & 0xFF;
    buf[9]  = (ts >> 8) & 0xFF;
    buf[10] = ts & 0xFF;
    // Order Ref (8 bytes)
    for (int i = 0; i < 8; ++i) buf[11 + i] = (ref >> (56 - 8 * i)) & 0xFF;
    buf[19] = side;
    // Shares (4 bytes)
    buf[20] = (shares >> 24) & 0xFF;
    buf[21] = (shares >> 16) & 0xFF;
    buf[22] = (shares >> 8) & 0xFF;
    buf[23] = shares & 0xFF;
    // Stock "AAPL    "
    std::memcpy(&buf[24], "AAPL    ", 8);
    // Price (4 bytes)
    buf[32] = (price >> 24) & 0xFF;
    buf[33] = (price >> 16) & 0xFF;
    buf[34] = (price >> 8) & 0xFF;
    buf[35] = price & 0xFF;
}

int main(int argc, char* argv[]) {
    std::string file_path;
    std::string shm_name = network::DEFAULT_SHM_NAME;
    std::string ifname;
    std::string dest_ip = "127.0.0.1";
    uint16_t port = 19998;
    int cpu_core = 2; // Default to pinned CPU core 2
    uint64_t rate_limit = 0; // 0 = unlimited max speed
    uint64_t max_count = 0;  // 0 = unlimited
    bool use_shm = true;
    bool synthetic = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--file" && i + 1 < argc) {
            file_path = argv[++i];
            use_shm = true;
        } else if (arg == "--shm") {
            use_shm = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                shm_name = argv[++i];
            }
        } else if (arg == "--iface" && i + 1 < argc) {
            ifname = argv[++i];
            use_shm = false;
        } else if (arg == "--ip" && i + 1 < argc) {
            dest_ip = argv[++i];
            use_shm = false;
        } else if (arg == "--port" && i + 1 < argc) {
            port = static_cast<uint16_t>(std::stoul(argv[++i]));
            use_shm = false;
        } else if ((arg == "--cpu" || arg == "-c") && i + 1 < argc) {
            cpu_core = std::stoi(argv[++i]);
        } else if (arg == "--rate" && i + 1 < argc) {
            rate_limit = std::stoull(argv[++i]);
        } else if (arg == "--count" && i + 1 < argc) {
            max_count = std::stoull(argv[++i]);
        } else if (arg == "--synthetic") {
            synthetic = true;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage of market_feeder:\n"
                      << "  --file <path>        Replay Nasdaq ITCH 5.0 binary feed file\n"
                      << "  --shm [name]         Inject via Zero-Copy Shared Memory DMA (default)\n"
                      << "  --iface <name>       Inject via Network Interface (e.g. veth_market)\n"
                      << "  --cpu, -c <core>     Pin feeder process to dedicated CPU Core (default: 2)\n"
                      << "  --rate <msgs/sec>    Throttle rate limit in msgs/sec (0 = max wire speed)\n"
                      << "  --count <N>          Push N messages then stop\n"
                      << "  --synthetic          Generate continuous simulated ITCH 5.0 ticks\n";
            return 0;
        }
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    if (cpu_core >= 0) {
        if (pin_thread_to_cpu(cpu_core)) {
            std::cout << "[Feeder] Pinned to dedicated CPU Core " << cpu_core << "\n";
        }
    }

    // --- Mode 1: Zero-Copy Shared Memory NIC DMA Injection ---
    if (use_shm) {
        std::cout << "[Feeder] Initializing Shared Memory DMA Channel (" << shm_name << ")...\n";
        network::SharedDmaChannel channel;
        // Attempt to connect to existing or create if engine hasn't started yet
        if (!channel.open(shm_name, false)) {
            std::cout << "[Feeder] Channel not found. Creating master channel " << shm_name << "...\n";
            if (!channel.open(shm_name, true)) {
                std::cerr << "[Feeder] Error: Unable to open or create shared DMA channel\n";
                return 1;
            }
        }

        std::cout << "[Feeder] Connected to NIC DMA Channel. Waiting for Engine handshake...\n";
        while (g_running && !channel.layout()->engine_ready.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        if (!g_running) return 0;
        std::cout << "[Feeder] Engine detected! Starting DMA packet streaming into NIC RX ring...\n";

        FILE* itch_file = nullptr;
        if (!file_path.empty() && !synthetic) {
            itch_file = std::fopen(file_path.c_str(), "rb");
            if (!itch_file) {
                std::cerr << "[Feeder] Failed to open ITCH file: " << file_path << "\n";
                return 1;
            }
            std::cout << "[Feeder] Replaying feed: " << file_path << "\n";
        } else {
            std::cout << "[Feeder] Generating synthetic line-rate market data ticks...\n";
        }

        uint64_t msg_count = 0;
        uint64_t bytes_pushed = 0;
        uint64_t frame_idx = 0;
        uint8_t buffer[8192];

        auto start_time = std::chrono::steady_clock::now();
        auto last_report = start_time;
        uint64_t last_count = 0;

        while (g_running && (max_count == 0 || msg_count < max_count)) {
            uint32_t msg_len = 0;

            if (itch_file) {
                // SoupBinTCP 2-byte length prefix
                uint8_t len_bytes[2];
                if (std::fread(len_bytes, 1, 2, itch_file) != 2) {
                    std::cout << "[Feeder] Reached end of ITCH file.\n";
                    break;
                }
                msg_len = (static_cast<uint16_t>(len_bytes[0]) << 8) | static_cast<uint16_t>(len_bytes[1]);
                if (msg_len == 0 || msg_len > sizeof(buffer)) continue;

                if (std::fread(buffer, 1, msg_len, itch_file) != msg_len) {
                    break;
                }
            } else {
                msg_len = 36;
                uint64_t ref = 1000000 + msg_count;
                uint32_t price = 15000 + (msg_count % 100);
                char side = (msg_count % 2 == 0) ? 'B' : 'S';
                generate_synthetic_itch(buffer, ref, price, 100, side);
            }

            // Grab next DMA frame slot in UMEM
            uint64_t frame_addr = (frame_idx++ % network::UMEM_NUM_FRAMES) * network::UMEM_FRAME_SIZE;
            uint8_t* dest_frame = channel.get_frame(frame_addr);

            // Copy packet payload directly into NIC UMEM frame memory (Hardware DMA transfer)
            std::memcpy(dest_frame, buffer, msg_len);

            // Push descriptor to NIC RX Ring
            while (g_running && !channel.rx_ring().enqueue(frame_addr, msg_len)) {
#if defined(__x86_64__) || defined(_M_X64)
                _mm_pause();
#endif
            }

            msg_count++;
            bytes_pushed += msg_len;

            // Optional rate limiting
            if (rate_limit > 0 && (msg_count % 1000 == 0)) {
                // Throttle check
                auto elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
                double expected_sec = static_cast<double>(msg_count) / rate_limit;
                if (expected_sec > elapsed_sec) {
                    std::this_thread::sleep_for(std::chrono::duration<double>(expected_sec - elapsed_sec));
                }
            }

            // Telemetry reporting every 1 second
            if (msg_count % 500000 == 0) {
                auto now = std::chrono::steady_clock::now();
                double delta = std::chrono::duration<double>(now - last_report).count();
                if (delta >= 1.0) {
                    double mps = (msg_count - last_count) / delta;
                    double mbps = (bytes_pushed / (1024.0 * 1024.0)) / std::chrono::duration<double>(now - start_time).count();
                    std::cout << "[Feeder] Pushed " << (msg_count / 1000000.0) << "M packets | Speed: "
                              << std::fixed << std::setprecision(2) << (mps / 1000000.0) << "M pkts/sec (" 
                              << mbps << " MB/s)\n";
                    last_report = now;
                    last_count = msg_count;
                }
            }
        }

        if (itch_file) std::fclose(itch_file);

        auto total_elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
        std::cout << "\n--- Feeder Summary ---\n"
                  << "Total Packets Injected: " << msg_count << "\n"
                  << "Total Bytes Transferred: " << (bytes_pushed / (1024 * 1024)) << " MB\n"
                  << "Elapsed Time:            " << total_elapsed << " s\n"
                  << "Average Throughput:      " << (msg_count / total_elapsed / 1000000.0) << " Million pkts/sec\n";
        return 0;
    }

    // --- Mode 2: Network / UDP Interface Wire Injection ---
    std::cout << "[Feeder] Network Injection Mode -> Target: " << dest_ip << ":" << port;
    if (!ifname.empty()) std::cout << " (Interface: " << ifname << ")";
    std::cout << "\n";

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        perror("socket");
        return 1;
    }

    sockaddr_in dest_addr{};
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_port = htons(port);
    inet_pton(AF_INET, dest_ip.c_str(), &dest_addr.sin_addr);

    uint64_t msg_count = 0;
    uint8_t pkt[128];
    auto start_time = std::chrono::steady_clock::now();

    while (g_running && (max_count == 0 || msg_count < max_count)) {
        generate_synthetic_itch(pkt, 2000000 + msg_count, 15000, 100, (msg_count % 2 == 0 ? 'B' : 'S'));
        sendto(sock, pkt, 36, 0, (struct sockaddr*)&dest_addr, sizeof(dest_addr));
        msg_count++;

        if (rate_limit > 0 && (msg_count % 500 == 0)) {
            auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_time).count();
            double expected = static_cast<double>(msg_count) / rate_limit;
            if (expected > elapsed) {
                std::this_thread::sleep_for(std::chrono::duration<double>(expected - elapsed));
            }
        }
    }

    close(sock);
    return 0;
}
