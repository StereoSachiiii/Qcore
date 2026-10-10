#pragma once
#include "order_book_manager.hpp"
#include "types/order.hpp"
#include "data/itch_file_parser.hpp"
#include "strategy/strategy.hpp"
#include <iostream>
#include <vector>
#include <chrono>
#include "network/af_xdp_socket.hpp"
#include "network/shared_dma_channel.hpp"
#include "utils/compiler.hpp"
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

template<typename StrategyType>
class HFTEngine {
private:
    OrderBookManager manager_;
    Order current_order_;
    StrategyType* strategy_;

    // Bitmap: bit N set if char N is a processable message type
    // Covers: A F E C X D U R S P Q
    static constexpr bool is_processable(char c) {
        return c=='A'||c=='F'||c=='E'||c=='C'||c=='X'||c=='D'||c=='U'||c=='R'||c=='S'||c=='P'||c=='Q';
    }
    static constexpr bool is_trade(char c) { return c=='P'||c=='E'; }

    // 256-bit lookup: processable_map_[type] is branch-free
    static constexpr auto make_map() {
        std::array<uint8_t, 256> m{};
        for (int i = 0; i < 256; i++) m[i] = is_processable(static_cast<char>(i)) ? 1 : 0;
        return m;
    }
    static constexpr auto make_trade_map() {
        std::array<uint8_t, 256> m{};
        for (int i = 0; i < 256; i++) m[i] = is_trade(static_cast<char>(i)) ? 1 : 0;
        return m;
    }
    static constexpr auto processable_map_ = make_map();
    static constexpr auto trade_map_ = make_trade_map();

public:
    HFTEngine(StrategyType& strategy) : strategy_(&strategy) {
        ITCHParser::init();
    }

    FORCE_INLINE void process_message(const uint8_t* data, uint32_t len = 0) {
        if (!strategy_) [[unlikely]] return;

        const uint8_t* payload = data;
        // Only inspect transport encapsulation if byte 0 is NOT already a recognized ITCH message
        if (!is_processable(static_cast<char>(data[0]))) {
            // Ethernet (14) + IPv4 (20) + UDP (8) = 42 bytes
            if (len >= 42 && data[12] == 0x08 && data[13] == 0x00 && data[23] == 0x11) {
                payload = data + 42;
            } else if (len >= 14 && is_processable(static_cast<char>(data[14]))) {
                payload = data + 14;
            }
        }

        if (!ITCHParser::parse(payload, current_order_)) return;

        strategy_->on_event(current_order_, manager_);

        OrderBook* book = manager_.process_order(current_order_);
        if (book) [[likely]] {
            strategy_->on_order_book_update(current_order_.stock_locate, *book, manager_);
            
            uint8_t type = static_cast<uint8_t>(current_order_.msg_type);
            if (trade_map_[type]) [[unlikely]] {
                strategy_->on_trade(current_order_.stock_locate, static_cast<double>(current_order_.price), current_order_.shares);
            }
        }
    }

    void on_trade(uint16_t locate [[maybe_unused]], double price [[maybe_unused]], uint32_t qty [[maybe_unused]]) {
    }    

    /**
     * Shared Memory DMA Mode: Inter-process zero-copy NIC DMA ring buffer channel
     */
    void run_shared_dma(const std::string& shm_name = network::DEFAULT_SHM_NAME) {
        network::SharedDmaChannel channel;
        if (!channel.open(shm_name, true)) {
            std::cerr << "[Engine] Failed to initialize Shared DMA Channel: " << shm_name << "\n";
            return;
        }

        channel.layout()->engine_ready.store(true, std::memory_order_release);
        std::cout << "[Engine] Mode: ZERO-COPY SHARED MEMORY NIC DMA (" << shm_name << ")\n"
                  << "[Engine] Engine is ready. Waiting for pinned Market Feeder process...\n";

        network::PacketDescriptor batch[8];
        uint64_t msg_count = 0;

        while (!strategy_->should_stop() && !channel.layout()->should_stop.load(std::memory_order_relaxed)) [[likely]] {
            size_t n = channel.rx_ring().dequeue_batch(batch, 8);
            if (n > 0) {
                for (size_t i = 0; i < n; ++i) {
                    // Lookahead: prefetch frame (i+1) and order hash bucket for message (i+1)
                    if (i + 1 < n) {
                        const uint8_t* next_raw = channel.get_frame(batch[i + 1].addr);
#if defined(__x86_64__) || defined(_M_X64)
                        _mm_prefetch(reinterpret_cast<const char*>(next_raw), _MM_HINT_T0);
#else
                        __builtin_prefetch(next_raw, 0, 3);
#endif
                        const uint8_t* next_payload = next_raw;
                        if (!is_processable(static_cast<char>(next_raw[0]))) {
                            if (batch[i + 1].len >= 42 && next_raw[12] == 0x08 && next_raw[13] == 0x00 && next_raw[23] == 0x11) {
                                next_payload = next_raw + 42;
                            } else if (batch[i + 1].len >= 14 && is_processable(static_cast<char>(next_raw[14]))) {
                                next_payload = next_raw + 14;
                            }
                        }

                        char next_type = static_cast<char>(next_payload[0]);
                        // Order book hash table lookups occur on:
                        // Add ('A', 'F'), Executed ('E', 'C'), Cancel ('X'), Delete ('D'), Replace ('U')
                        if (next_type == 'A' || next_type == 'F' || next_type == 'E' ||
                            next_type == 'C' || next_type == 'X' || next_type == 'D' || next_type == 'U') {
                            uint16_t next_locate = (static_cast<uint16_t>(next_payload[1]) << 8) | next_payload[2];
                            uint64_t next_ref = (static_cast<uint64_t>(next_payload[11]) << 56) |
                                                (static_cast<uint64_t>(next_payload[12]) << 48) |
                                                (static_cast<uint64_t>(next_payload[13]) << 40) |
                                                (static_cast<uint64_t>(next_payload[14]) << 32) |
                                                (static_cast<uint64_t>(next_payload[15]) << 24) |
                                                (static_cast<uint64_t>(next_payload[16]) << 16) |
                                                (static_cast<uint64_t>(next_payload[17]) << 8)  |
                                                next_payload[18];

                            OrderBook* next_book = manager_.get_book(next_locate);
                            if (next_book) {
                                next_book->prefetch_order_bucket(next_ref);
                            }
                        }
                    }

                    uint8_t* frame_ptr = channel.get_frame(batch[i].addr);
                    process_message(frame_ptr, batch[i].len);
                    channel.fill_ring().enqueue(batch[i].addr, network::UMEM_FRAME_SIZE);
                    msg_count++;
                }
                channel.layout()->total_rx_packets.store(msg_count, std::memory_order_relaxed);
            } else {
#if defined(__x86_64__) || defined(_M_X64)
                _mm_pause();
#endif
            }
        }

        channel.layout()->engine_ready.store(false, std::memory_order_release);
        std::cout << "[Engine] Shared DMA Ingestion finished. Total messages processed: " << msg_count << "\n";
    }

    /**
     * Bare-Metal Kernel-Bypass AF_XDP Zero-Copy Ingestion Loop
     */
    void run_af_xdp_live(const std::string& ifname, uint32_t queue_id = 0, bool force_zero_copy = true) {
        network::LinuxAfXdpSocket xsk;
        if (!xsk.init(ifname, queue_id, force_zero_copy, true)) {
            std::cerr << "[Engine] Failed to initialize AF_XDP socket on interface: " << ifname << "\n";
            return;
        }

        std::cout << "[Engine] Starting Bare-Metal AF_XDP Zero-Copy Ingestion Loop on " 
                  << ifname << " (Queue " << queue_id << ")...\n";

        uint64_t msg_count = 0;
        
        while (!strategy_->should_stop()) [[likely]] {
            size_t n = xsk.poll_rx([&](const uint8_t* raw_frame, uint32_t len) {
                // Parse and process ITCH packet payload directly off NIC DMA frame
                process_message(raw_frame, len);
                msg_count++;
            }, 64);

            if (n == 0) {
#if defined(__x86_64__) || defined(_M_X64)
                _mm_pause();
#endif
            }
        }
        std::cout << "[Engine] AF_XDP Ingestion terminated. Total messages processed: " << msg_count << "\n";
    }

    /**
     * Unified Run Dispatcher: Dispatches to either AF_XDP NIC interface or Shared DMA ring channel
     */
    void run(const std::string& target, uint32_t queue_id = 0, bool force_zero_copy = true) {
        if (target == "shm" || target == "--shm" || target.rfind("/", 0) == 0) {
            std::string name = (target == "shm" || target == "--shm") ? network::DEFAULT_SHM_NAME : target;
            run_shared_dma(name);
        } else {
            run_af_xdp_live(target, queue_id, force_zero_copy);
        }
    }

    OrderBookManager& get_manager() { return manager_; }
};
