#pragma once

#include "hugepage_memory.hpp"
#include <cstdint>
#include <atomic>
#include <cstring>
#include <cassert>
#include "../utils/compiler.hpp"

#if defined(__linux__)
#include <linux/if_xdp.h>
#include <linux/if_link.h>
#include <sys/socket.h>
#include <net/if.h>
#endif

namespace network {

// Frame size for each packet buffer in the UMEM (typically 2048 or 4096 bytes)
constexpr size_t UMEM_FRAME_SIZE = 4096;
constexpr size_t UMEM_NUM_FRAMES = 8192; // 32MB UMEM ring
constexpr size_t UMEM_TOTAL_SIZE = UMEM_FRAME_SIZE * UMEM_NUM_FRAMES;

struct alignas(64) PacketDescriptor {
    uint64_t addr;      // Offset into the UMEM memory area
    uint32_t len;       // Length of packet frame
    uint32_t flags;
};

// High-speed Lockless SPSC Ring for Zero-Copy DMA packet descriptors
class alignas(64) PacketRingBuffer {
private:
    static constexpr size_t RING_CAPACITY = 8192;
    static constexpr size_t RING_MASK = RING_CAPACITY - 1;

    alignas(64) std::atomic<uint32_t> producer_head_{0};
    alignas(64) std::atomic<uint32_t> consumer_tail_{0};
    
    PacketDescriptor ring_[RING_CAPACITY];

public:
    PacketRingBuffer() {
        std::memset(ring_, 0, sizeof(ring_));
    }

    FORCE_INLINE bool enqueue(uint64_t addr, uint32_t len) {
        uint32_t head = producer_head_.load(std::memory_order_relaxed);
        uint32_t tail = consumer_tail_.load(std::memory_order_acquire);
        if (((head + 1) & RING_MASK) == (tail & RING_MASK)) {
            return false; // Ring full
        }
        ring_[head & RING_MASK] = {addr, len, 0};
        producer_head_.store(head + 1, std::memory_order_release);
        return true;
    }

    FORCE_INLINE bool dequeue(PacketDescriptor& desc) {
        uint32_t tail = consumer_tail_.load(std::memory_order_relaxed);
        uint32_t head = producer_head_.load(std::memory_order_acquire);
        if (tail == head) {
            return false; // Ring empty
        }
        desc = ring_[tail & RING_MASK];
        consumer_tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    FORCE_INLINE size_t dequeue_batch(PacketDescriptor* descs, size_t max_batch) {
        uint32_t tail = consumer_tail_.load(std::memory_order_relaxed);
        uint32_t head = producer_head_.load(std::memory_order_acquire);
        uint32_t count = head - tail;
        if (count == 0) return 0;
        if (count > max_batch) count = static_cast<uint32_t>(max_batch);

        for (uint32_t i = 0; i < count; ++i) {
            descs[i] = ring_[(tail + i) & RING_MASK];
        }
        consumer_tail_.store(tail + count, std::memory_order_release);
        return count;
    }

    FORCE_INLINE bool peek(PacketDescriptor& desc, uint32_t offset = 0) const {
        uint32_t tail = consumer_tail_.load(std::memory_order_relaxed);
        uint32_t head = producer_head_.load(std::memory_order_acquire);
        if ((head - tail) <= offset) return false;
        desc = ring_[(tail + offset) & RING_MASK];
        return true;
    }

    FORCE_INLINE size_t available() const {
        uint32_t head = producer_head_.load(std::memory_order_relaxed);
        return (head >= consumer_tail_) ? (head - consumer_tail_) : (RING_CAPACITY - (consumer_tail_ - head));
    }
};

class XdpUmem {
private:
    void* umem_area_ = nullptr;
    size_t size_ = 0;
    bool is_hugepage_ = false;

public:
    XdpUmem() = default;

    bool init(size_t total_size = UMEM_TOTAL_SIZE, bool use_hugepages = true) {
        size_ = total_size;
        is_hugepage_ = use_hugepages;

        if (use_hugepages) {
            umem_area_ = HugepageMemory::allocate(size_, HugepageSize::DEFAULT_2MB);
        } else {
            umem_area_ = HugepageMemory::allocate(size_, HugepageSize::STANDARD_4KB);
        }

        if (!umem_area_) {
            return false;
        }

        std::memset(umem_area_, 0, size_);
        return true;
    }

    ~XdpUmem() {
        if (umem_area_) {
            HugepageMemory::deallocate(umem_area_, size_, 
                is_hugepage_ ? HugepageSize::DEFAULT_2MB : HugepageSize::STANDARD_4KB);
            umem_area_ = nullptr;
        }
    }

    FORCE_INLINE void* get_frame(uint64_t addr) const {
        return static_cast<uint8_t*>(umem_area_) + addr;
    }

    FORCE_INLINE void* base_address() const {
        return umem_area_;
    }

    FORCE_INLINE size_t size() const {
        return size_;
    }
};

} // namespace network
