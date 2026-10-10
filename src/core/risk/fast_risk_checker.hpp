#pragma once

#include <cstdint>
#include <atomic>
#include "../utils/compiler.hpp"

namespace risk {

struct alignas(64) RiskLimits {
    uint32_t max_order_qty = 10'000;         // Max shares per single order
    uint32_t max_order_notional = 500'000;    // Max dollar value per single order (e.g. $500k)
    int32_t  max_position = 25'000;          // Max net long/short shares
    uint32_t max_price_deviation_bps = 500;  // 5% fat finger band from current BBO (in bps)
    uint32_t max_orders_per_sec = 25'000;    // Rate limiting
};

enum class RiskRejectReason : uint8_t {
    NONE = 0,
    MAX_QTY_EXCEEDED,
    MAX_NOTIONAL_EXCEEDED,
    POSITION_LIMIT_EXCEEDED,
    FAT_FINGER_PRICE,
    RATE_LIMIT_EXCEEDED
};

/**
 * High-Speed Pre-Trade Risk Engine
 * - Branch-light integer arithmetic
 * - Pinned in L1 cache
 * - Sub-5 nanosecond check latency
 */
class alignas(64) FastRiskChecker {
private:
    RiskLimits limits_{};
    alignas(64) int32_t current_position_{0};
    
    // Fast Token Bucket Rate Limiter
    alignas(64) uint64_t last_token_tsc_{0};
    uint32_t tokens_{0};
    uint64_t tsc_cycles_per_token_{100};

public:
    FastRiskChecker() = default;

    explicit FastRiskChecker(const RiskLimits& limits) : limits_(limits) {}

    void set_limits(const RiskLimits& limits) {
        limits_ = limits;
    }

    /**
     * Fast-path inline risk check:
     * Validates qty, notional, position bounds, and reference price deviation.
     */
    FORCE_INLINE RiskRejectReason check_order(char side, 
                                             uint32_t shares, 
                                             uint32_t price, 
                                             uint32_t bbo_ref_price) const {
        // 1. Max Order Quantity Check
        if (shares > limits_.max_order_qty) [[unlikely]] {
            return RiskRejectReason::MAX_QTY_EXCEEDED;
        }

        // 2. Max Notional Value Check (price * shares / 10,000 for 4-decimal fixed price)
        uint64_t notional = (static_cast<uint64_t>(shares) * price) / 10000;
        if (notional > limits_.max_order_notional) [[unlikely]] {
            return RiskRejectReason::MAX_NOTIONAL_EXCEEDED;
        }

        // 3. Position Limit Check
        int32_t new_pos = (side == 'B') ? (current_position_ + static_cast<int32_t>(shares))
                                        : (current_position_ - static_cast<int32_t>(shares));
        if (new_pos > limits_.max_position || new_pos < -limits_.max_position) [[unlikely]] {
            return RiskRejectReason::POSITION_LIMIT_EXCEEDED;
        }

        // 4. Fat-Finger Price Band Check
        if (bbo_ref_price > 0) [[likely]] {
            uint32_t max_dev = (bbo_ref_price * limits_.max_price_deviation_bps) / 10000;
            if (price > bbo_ref_price + max_dev || price < bbo_ref_price - max_dev) [[unlikely]] {
                return RiskRejectReason::FAT_FINGER_PRICE;
            }
        }

        return RiskRejectReason::NONE;
    }

    FORCE_INLINE void on_fill(char side, uint32_t shares) {
        if (side == 'B') {
            current_position_ += static_cast<int32_t>(shares);
        } else {
            current_position_ -= static_cast<int32_t>(shares);
        }
    }

    FORCE_INLINE int32_t current_position() const { return current_position_; }
};

} // namespace risk
