#pragma once

#include "xdp_umem.hpp"
#include "../types/order.hpp"
#include "../data/itch_file_parser.hpp"
#include "../utils/compiler.hpp"
#include <cstdint>
#include <functional>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace network {

// In-place zero-copy dispatcher directly from DMA frame in UMEM
class ZeroCopyMarketDataReceiver {
private:
    XdpUmem umem_;
    PacketRingBuffer rx_ring_;
    PacketRingBuffer fill_ring_; // Return frames back to NIC DMA pool

public:
    ZeroCopyMarketDataReceiver() = default;

    bool init(bool use_hugepages = true) {
        if (!umem_.init(UMEM_TOTAL_SIZE, use_hugepages)) {
            return false;
        }

        // Pre-populate fill ring with all available UMEM frame addresses
        for (size_t i = 0; i < UMEM_NUM_FRAMES; ++i) {
            uint64_t addr = i * UMEM_FRAME_SIZE;
            fill_ring_.enqueue(addr, UMEM_FRAME_SIZE);
        }

        return true;
    }

    FORCE_INLINE XdpUmem& umem() { return umem_; }
    FORCE_INLINE PacketRingBuffer& rx_ring() { return rx_ring_; }
    FORCE_INLINE PacketRingBuffer& fill_ring() { return fill_ring_; }

    /**
     * Busy-poll the RX ring and directly dispatch in-place without copying payload bytes.
     * Handler signature: void(const uint8_t* raw_msg_ptr, uint32_t len)
     */
    template <typename MsgHandler>
    FORCE_INLINE size_t poll_and_dispatch(MsgHandler&& handler, size_t max_batch = 64) {
        size_t processed = 0;
        PacketDescriptor desc;

        while (processed < max_batch && rx_ring_.dequeue(desc)) {
            const uint8_t* frame_ptr = static_cast<const uint8_t*>(umem_.get_frame(desc.addr));
            
            // Software prefetch payload to L1 cache
#if defined(__x86_64__) || defined(_M_X64)
            _mm_prefetch(reinterpret_cast<const char*>(frame_ptr), _MM_HINT_T0);
#endif

            // In-place zero-copy execution directly over UMEM frame
            handler(frame_ptr, desc.len);

            // Recycle frame back to NIC fill ring
            fill_ring_.enqueue(desc.addr, UMEM_FRAME_SIZE);
            processed++;
        }

        return processed;
    }
};

} // namespace network
