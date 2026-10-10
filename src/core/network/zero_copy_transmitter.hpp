#pragma once

#include "xdp_umem.hpp"
#include "../execution/ouch_order_template.hpp"
#include "../risk/fast_risk_checker.hpp"
#include "../utils/compiler.hpp"
#include <cstdint>
#include <iostream>

namespace network {

/**
 * Zero-Copy AF_XDP Transmitter
 * Direct DMA submission of order packets into NIC TX rings.
 */
class alignas(64) ZeroCopyOrderTransmitter {
private:
    XdpUmem tx_umem_;
    PacketRingBuffer tx_ring_;
    PacketRingBuffer completion_ring_;
    
    risk::FastRiskChecker risk_checker_;
    execution::OuchOrderTemplate order_template_;

    uint64_t current_frame_idx_{0};

public:
    ZeroCopyOrderTransmitter() = default;

    bool init(const char* firm_id, const char* symbol, bool use_hugepages = true) {
        if (!tx_umem_.init(UMEM_TOTAL_SIZE, use_hugepages)) {
            return false;
        }

        order_template_.init(firm_id, symbol, 'P');
        return true;
    }

    void set_risk_limits(const risk::RiskLimits& limits) {
        risk_checker_.set_limits(limits);
    }

    /**
     * Hot-path Tick-to-Wire Order Generation & Direct TX Submission:
     * 1. Evaluates Pre-trade Risk.
     * 2. Formats OUCH packet directly into TX UMEM DMA buffer.
     * 3. Submits descriptor to TX ring for instant wire transmission.
     */
    FORCE_INLINE bool send_order(char side, 
                                 uint32_t shares, 
                                 uint32_t price, 
                                 uint32_t bbo_ref_price) {
        // Step 1: Inline Pre-Trade Risk Check
        risk::RiskRejectReason reject = risk_checker_.check_order(side, shares, price, bbo_ref_price);
        if (reject != risk::RiskRejectReason::NONE) [[unlikely]] {
            return false; // Dropped by risk filter
        }

        // Step 2: Grab next TX UMEM frame slot
        uint64_t frame_offset = (current_frame_idx_++ % UMEM_NUM_FRAMES) * UMEM_FRAME_SIZE;
        uint8_t* frame_ptr = static_cast<uint8_t*>(tx_umem_.get_frame(frame_offset));

        // Step 3: Fast in-place order template patching directly in DMA memory
        uint32_t msg_len = order_template_.format_order(frame_ptr, side, shares, price);

        // Step 4: Enqueue descriptor to TX Ring (Submits packet to NIC DMA)
        bool enqueued = tx_ring_.enqueue(frame_offset, msg_len);
        if (enqueued) [[likely]] {
            risk_checker_.on_fill(side, shares);
            return true;
        }

        return false;
    }

    FORCE_INLINE PacketRingBuffer& tx_ring() { return tx_ring_; }
    FORCE_INLINE const risk::FastRiskChecker& risk_checker() const { return risk_checker_; }
};

} // namespace network
