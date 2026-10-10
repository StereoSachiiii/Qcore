#pragma once

#include "hugepage_memory.hpp"
#include "../utils/compiler.hpp"
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <stdexcept>

#if defined(__linux__)
#include <linux/if_xdp.h>
#include <linux/if_link.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <net/if.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <bpf/bpf.h>
#if __has_include(<xdp/xsk.h>)
#include <xdp/xsk.h>
#elif __has_include(<bpf/xsk.h>)
#include <bpf/xsk.h>
#endif
#endif

namespace network {

// Kernel AF_XDP default configurations for 10G/25G/100G NICs
constexpr size_t XSK_RING_NUM_DESCS = 4096;
constexpr size_t XSK_FRAME_SIZE = 4096;
constexpr size_t XSK_UMEM_SIZE = XSK_RING_NUM_DESCS * XSK_FRAME_SIZE;

#if defined(__linux__)

struct XskRing {
    struct xsk_ring_prod fill;
    struct xsk_ring_cons comp;
    struct xsk_ring_cons rx;
    struct xsk_ring_prod tx;
};

class LinuxAfXdpSocket {
private:
    std::string ifname_;
    uint32_t queue_id_ = 0;
    
    void* umem_buffer_ = nullptr;
    size_t umem_size_ = 0;
    
    struct xsk_umem_info {
        struct xsk_ring_prod fq;
        struct xsk_ring_cons cq;
        struct xsk_umem* umem;
        void* buffer;
    } umem_info_{};

    struct xsk_socket_info {
        struct xsk_ring_cons rx;
        struct xsk_ring_prod tx;
        struct xsk_socket* xsk;
        int fd;
    } xsk_info_{};

    bool is_zerocopy_ = false;

public:
    LinuxAfXdpSocket() = default;

    ~LinuxAfXdpSocket() {
        cleanup();
    }

    bool init(const std::string& ifname, uint32_t queue_id, bool force_zero_copy = true, bool use_hugepages = true) {
        ifname_ = ifname;
        queue_id_ = queue_id;
        umem_size_ = XSK_UMEM_SIZE;

        // 1. Allocate pinned Hugepage memory (2MB / 1GB)
        if (use_hugepages) {
            umem_buffer_ = HugepageMemory::allocate(umem_size_, HugepageSize::DEFAULT_2MB);
        } else {
            umem_buffer_ = HugepageMemory::allocate(umem_size_, HugepageSize::STANDARD_4KB);
        }

        if (!umem_buffer_) {
            std::cerr << "[AF_XDP] Failed to allocate Hugepage UMEM buffer\n";
            return false;
        }

        // 2. Configure UMEM with Linux kernel
        struct xsk_umem_config uconfig = {
            .fill_size = XSK_RING_NUM_DESCS,
            .comp_size = XSK_RING_NUM_DESCS,
            .frame_size = XSK_FRAME_SIZE,
            .frame_headroom = XSK_UMEM__DEFAULT_FRAME_HEADROOM,
            .flags = 0
        };

        int ret = xsk_umem__create(&umem_info_.umem, 
                                   umem_buffer_, 
                                   umem_size_, 
                                   &umem_info_.fq, 
                                   &umem_info_.cq, 
                                   &uconfig);
        if (ret) {
            std::cerr << "[AF_XDP] xsk_umem__create failed with code: " << ret << " (" << strerror(-ret) << ")\n";
            cleanup();
            return false;
        }
        umem_info_.buffer = umem_buffer_;

        // 3. Configure Hardware XSK Socket
        struct xsk_socket_config xconfig = {
            .rx_size = XSK_RING_NUM_DESCS,
            .tx_size = XSK_RING_NUM_DESCS,
            .libbpf_flags = 0,
            .xdp_flags = force_zero_copy ? XDP_FLAGS_DRV_MODE : XDP_FLAGS_SKB_MODE,
            .bind_flags = static_cast<uint16_t>(
                (force_zero_copy ? XDP_ZEROCOPY : XDP_COPY) | XDP_USE_NEED_WAKEUP
            )
        };

        ret = xsk_socket__create(&xsk_info_.xsk, 
                                 ifname.c_str(), 
                                 queue_id, 
                                 umem_info_.umem, 
                                 &xsk_info_.rx, 
                                 &xsk_info_.tx, 
                                 &xconfig);
        if (ret) {
            if (force_zero_copy) {
                std::cerr << "[AF_XDP] Zero-Copy hardware driver bind failed (" << strerror(-ret) 
                          << "). Falling back to copy mode...\n";
                xconfig.xdp_flags = XDP_FLAGS_SKB_MODE;
                xconfig.bind_flags = XDP_COPY;
                ret = xsk_socket__create(&xsk_info_.xsk, ifname.c_str(), queue_id, 
                                         umem_info_.umem, &xsk_info_.rx, &xsk_info_.tx, &xconfig);
                if (ret) {
                    std::cerr << "[AF_XDP] Fallback xsk_socket__create failed: " << strerror(-ret) << "\n";
                    cleanup();
                    return false;
                }
                is_zerocopy_ = false;
            } else {
                cleanup();
                return false;
            }
        } else {
            is_zerocopy_ = true;
        }

        xsk_info_.fd = xsk_socket__fd(xsk_info_.xsk);

        // 4. Pre-populate Fill Ring with frame tokens for NIC DMA
        uint32_t idx = 0;
        ret = xsk_ring_prod__reserve(&umem_info_.fq, XSK_RING_NUM_DESCS, &idx);
        if (ret == XSK_RING_NUM_DESCS) {
            for (size_t i = 0; i < XSK_RING_NUM_DESCS; ++i) {
                *xsk_ring_prod__fill_addr(&umem_info_.fq, idx++) = i * XSK_FRAME_SIZE;
            }
            xsk_ring_prod__submit(&umem_info_.fq, XSK_RING_NUM_DESCS);
        }

        std::cout << "[AF_XDP] Successfully initialized on interface " << ifname 
                  << " (Queue " << queue_id << ") | Mode: " 
                  << (is_zerocopy_ ? "ZERO-COPY DIRECT NIC DMA" : "COPY (SKB)") << "\n";
        return true;
    }

    /**
     * Polls the physical NIC RX Ring with zero kernel transitions in the fast path.
     * Invokes handler(frame_ptr, length) in-place directly from the DMA buffer.
     */
    template <typename PacketHandler>
    FORCE_INLINE size_t poll_rx(PacketHandler&& handler, size_t batch_size = 64) {
        uint32_t idx_rx = 0;
        uint32_t rcvd = xsk_ring_cons__peek(&xsk_info_.rx, batch_size, &idx_rx);
        if (!rcvd) {
            // Check if kernel driver requires wakeup
            if (xsk_ring_prod__needs_wakeup(&umem_info_.fq)) {
                struct pollfd pfd = { .fd = xsk_info_.fd, .events = POLLIN, .revents = 0 };
                poll(&pfd, 1, 0);
            }
            return 0;
        }

        // Process packets in-place
        for (uint32_t i = 0; i < rcvd; ++i) {
            const struct xdp_desc* desc = xsk_ring_cons__rx_desc(&xsk_info_.rx, idx_rx++);
            uint64_t addr = desc->addr;
            uint32_t len = desc->len;

            uint8_t* pkt_ptr = static_cast<uint8_t*>(xsk_umem__get_data(umem_info_.buffer, addr));

            // Execute trading logic / parser in-place on DMA frame
            handler(pkt_ptr, len);
        }

        xsk_ring_cons__release(&xsk_info_.rx, rcvd);

        // Recycle frames back to NIC DMA Fill Ring
        uint32_t idx_fq = 0;
        if (xsk_ring_prod__reserve(&umem_info_.fq, rcvd, &idx_fq) == rcvd) {
            for (uint32_t i = 0; i < rcvd; ++i) {
                // Return frame addresses back to fill ring
                const struct xdp_desc* desc = xsk_ring_cons__rx_desc(&xsk_info_.rx, idx_rx - rcvd + i);
                *xsk_ring_prod__fill_addr(&umem_info_.fq, idx_fq++) = desc->addr;
            }
            xsk_ring_prod__submit(&umem_info_.fq, rcvd);
        }

        return rcvd;
    }

    FORCE_INLINE bool is_zero_copy() const { return is_zerocopy_; }

private:
    void cleanup() {
        if (xsk_info_.xsk) {
            xsk_socket__delete(xsk_info_.xsk);
            xsk_info_.xsk = nullptr;
        }
        if (umem_info_.umem) {
            xsk_umem__delete(umem_info_.umem);
            umem_info_.umem = nullptr;
        }
        if (umem_buffer_) {
            HugepageMemory::deallocate(umem_buffer_, umem_size_, HugepageSize::DEFAULT_2MB);
            umem_buffer_ = nullptr;
        }
    }
};

#else

// Windows / Non-Linux Mock & Simulation Stub
class LinuxAfXdpSocket {
public:
    bool init(const std::string& ifname, uint32_t queue_id, bool = true, bool = true) {
        std::cout << "[AF_XDP Mock] AF_XDP is natively compiled on Linux bare-metal. (Interface: " 
                  << ifname << ", Queue: " << queue_id << ")\n";
        return true;
    }

    template <typename PacketHandler>
    FORCE_INLINE size_t poll_rx(PacketHandler&&, size_t = 64) {
        return 0;
    }

    bool is_zero_copy() const { return true; }
};

#endif

} // namespace network
