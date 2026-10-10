#pragma once

#include <cstdint>
#include <cstring>
#include <array>
#include "../utils/compiler.hpp"

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace execution {

#pragma pack(push, 1)

/**
 * NASDAQ OUCH 5.0 Enter Order Message (48 bytes binary layout)
 */
struct OuchEnterOrderMsg {
    char     type;                // 'O' for Enter Order
    uint32_t order_token;         // Unique client order token
    char     buy_sell_indicator;  // 'B' = Buy, 'S' = Sell
    uint32_t shares;              // Quantity of shares
    char     stock[8];            // Right-padded symbol (e.g. "AAPL    ")
    uint32_t price;               // Fixed-point price (4 decimal places)
    uint32_t time_in_force;       // TIF (0 = IOC, 99999 = Day)
    char     firm[4];             // Firm identifier
    char     display;             // 'Y' = Displayed, 'N' = Non-displayed
    char     capacity;            // 'A' = Agency, 'P' = Principal
    char     intermarket_sweep;   // 'N' or 'Y'
    uint32_t minimum_quantity;    // Min quantity
    char     cross_type;          // 'N' = Continuous, 'O' = Open, 'C' = Close
    char     customer_type;       // 'R' = Retail, 'N' = Non-retail
};

#pragma pack(pop)

static_assert(sizeof(OuchEnterOrderMsg) == 39, "OUCH Enter Order packet must be exactly 39 bytes");

/**
 * Pre-baked OUCH 5.0 Order Template
 * Avoids formatting/serializing at runtime. Only modifies hot dynamic fields (Token, Shares, Price).
 */
class alignas(64) OuchOrderTemplate {
private:
    alignas(64) OuchEnterOrderMsg base_template_{};
    uint32_t next_order_token_{1};

public:
    OuchOrderTemplate() = default;

    void init(const char* firm_id, const char* symbol, char capacity = 'P') {
        std::memset(&base_template_, 0, sizeof(base_template_));
        base_template_.type = 'O';
        base_template_.buy_sell_indicator = 'B';
        base_template_.time_in_force = 0; // IOC by default for aggressive HFT liquidity taker
        base_template_.display = 'Y';
        base_template_.capacity = capacity;
        base_template_.intermarket_sweep = 'N';
        base_template_.minimum_quantity = 0;
        base_template_.cross_type = 'N';
        base_template_.customer_type = 'N';

        std::memcpy(base_template_.firm, firm_id, 4);
        
        // Pad symbol with spaces up to 8 bytes
        std::memset(base_template_.stock, ' ', 8);
        size_t len = std::strlen(symbol);
        std::memcpy(base_template_.stock, symbol, (len < 8 ? len : 8));
    }

    /**
     * Hot-path zero-copy order serialization:
     * Directly stamps out order bytes to target DMA frame memory and updates only hot fields.
     */
    FORCE_INLINE uint32_t format_order(uint8_t* destination_buffer, 
                                       char side, 
                                       uint32_t shares, 
                                       uint32_t price) {
        // Fast 64-byte aligned copy of template
        std::memcpy(destination_buffer, &base_template_, sizeof(OuchEnterOrderMsg));

        OuchEnterOrderMsg* msg = reinterpret_cast<OuchEnterOrderMsg*>(destination_buffer);
        msg->order_token = next_order_token_++;
        msg->buy_sell_indicator = side;
        msg->shares = shares;
        msg->price = price;

        return sizeof(OuchEnterOrderMsg);
    }
};

} // namespace execution
