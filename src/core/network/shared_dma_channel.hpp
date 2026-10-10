#pragma once

#include "xdp_umem.hpp"
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string>
#include <iostream>
#include <cstring>
#include <cerrno>

#if defined(__linux__)
#include <sched.h>
#include <pthread.h>

inline bool pin_thread_to_cpu(int cpu_id) {
    if (cpu_id < 0) return true;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu_id, &cpuset);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
    if (rc != 0) {
        std::cerr << "[CorePin] Warning: Failed to pin thread to CPU " << cpu_id 
                  << " (" << strerror(rc) << ")\n";
        return false;
    }
    return true;
}
#else
inline bool pin_thread_to_cpu(int) { return true; }
#endif

namespace network {

constexpr const char* DEFAULT_SHM_NAME = "/hft_nic_dma_channel";

/**
 * Shared Layout mapped into POSIX Shared Memory (/dev/shm)
 * Emulates the NIC Hardware DMA Descriptor Rings and UMEM Frame Buffers between
 * the market feeder and the HFT trading engine.
 */
struct alignas(64) SharedDmaLayout {
    alignas(64) PacketRingBuffer rx_ring;   // Feeder -> Engine (Inbound Market Data DMA)
    alignas(64) PacketRingBuffer tx_ring;   // Engine -> Feeder (Outbound OUCH Orders DMA)
    alignas(64) PacketRingBuffer fill_ring; // Recycled UMEM frame pool
    
    alignas(64) std::atomic<bool> engine_ready{false};
    alignas(64) std::atomic<bool> feeder_ready{false};
    alignas(64) std::atomic<bool> should_stop{false};

    alignas(64) std::atomic<uint64_t> total_rx_packets{0};
    alignas(64) std::atomic<uint64_t> total_tx_packets{0};

    // 32MB UMEM Packet Frame Storage (Direct DMA memory target)
    alignas(4096) uint8_t umem_frames[UMEM_TOTAL_SIZE];
};

class SharedDmaChannel {
private:
    std::string shm_name_;
    int shm_fd_ = -1;
    SharedDmaLayout* layout_ = nullptr;
    bool is_owner_ = false;

public:
    SharedDmaChannel() = default;

    ~SharedDmaChannel() {
        close_channel();
    }

    bool open(const std::string& shm_name = DEFAULT_SHM_NAME, bool create = false) {
        shm_name_ = shm_name;
        is_owner_ = create;
        size_t total_size = sizeof(SharedDmaLayout);

        if (create) {
            shm_unlink(shm_name_.c_str());
            shm_fd_ = shm_open(shm_name_.c_str(), O_CREAT | O_RDWR, 0666);
            if (shm_fd_ < 0) {
                perror("[SharedDMA] shm_open create failed");
                return false;
            }

            if (ftruncate(shm_fd_, static_cast<off_t>(total_size)) < 0) {
                perror("[SharedDMA] ftruncate failed");
                close(shm_fd_);
                shm_fd_ = -1;
                return false;
            }
        } else {
            shm_fd_ = shm_open(shm_name_.c_str(), O_RDWR, 0666);
            if (shm_fd_ < 0) {
                perror("[SharedDMA] shm_open attach failed (Is engine or feeder running?)");
                return false;
            }
        }

        void* ptr = mmap(nullptr, total_size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd_, 0);
        if (ptr == MAP_FAILED) {
            perror("[SharedDMA] mmap failed");
            close(shm_fd_);
            shm_fd_ = -1;
            return false;
        }

        layout_ = static_cast<SharedDmaLayout*>(ptr);

        // Lock and prefault pages to prevent swapping and page faults
#if defined(__linux__)
        mlock(layout_, total_size);
#endif

        if (create) {
            new (layout_) SharedDmaLayout();

            // Pre-populate fill ring with all available UMEM frame offsets
            for (size_t i = 0; i < UMEM_NUM_FRAMES; ++i) {
                uint64_t addr = i * UMEM_FRAME_SIZE;
                layout_->fill_ring.enqueue(addr, UMEM_FRAME_SIZE);
            }
        }

        return true;
    }

    void close_channel() {
        if (layout_) {
            munmap(layout_, sizeof(SharedDmaLayout));
            layout_ = nullptr;
        }
        if (shm_fd_ >= 0) {
            close(shm_fd_);
            shm_fd_ = -1;
        }
    }

    void unlink_channel() {
        if (!shm_name_.empty()) {
            shm_unlink(shm_name_.c_str());
        }
    }

    FORCE_INLINE SharedDmaLayout* layout() { return layout_; }
    FORCE_INLINE PacketRingBuffer& rx_ring() { return layout_->rx_ring; }
    FORCE_INLINE PacketRingBuffer& tx_ring() { return layout_->tx_ring; }
    FORCE_INLINE PacketRingBuffer& fill_ring() { return layout_->fill_ring; }

    FORCE_INLINE uint8_t* get_frame(uint64_t addr) {
        return &layout_->umem_frames[addr % UMEM_TOTAL_SIZE];
    }
};

} // namespace network
