#pragma once

#include <cstdint>
#include <vector>
#include <array>
#include <chrono>
#include <thread>
#include <algorithm>
#include <numeric>
#include <cmath>
#include <iostream>
#include <iomanip>
#include "../utils/compiler.hpp"

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

namespace metrics {

// High-precision, calibrated TSC reader
class alignas(64) TscClock {
private:
    double cycles_per_ns_ = 1.0;
    double ns_per_cycle_ = 1.0;

public:
    static TscClock& instance() {
        static TscClock clock;
        return clock;
    }

    TscClock() {
        calibrate();
    }

    void calibrate(uint32_t sleep_ms = 50) {
        auto t0 = std::chrono::high_resolution_clock::now();
        uint64_t r0 = now_cycles();
        std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        auto t1 = std::chrono::high_resolution_clock::now();
        uint64_t r1 = now_cycles();

        uint64_t ns_elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        if (ns_elapsed > 0 && (r1 > r0)) {
            cycles_per_ns_ = static_cast<double>(r1 - r0) / ns_elapsed;
            ns_per_cycle_ = 1.0 / cycles_per_ns_;
        }
    }

    FORCE_INLINE static uint64_t now_cycles() {
#if defined(__x86_64__) || defined(_M_X64)
        unsigned int aux;
        return __rdtscp(&aux);
#else
        return static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
    }

    FORCE_INLINE double cycles_to_ns(uint64_t cycles) const {
        return static_cast<double>(cycles) * ns_per_cycle_;
    }

    FORCE_INLINE double cycles_per_ns() const {
        return cycles_per_ns_;
    }
};

/**
 * Lockless, pre-allocated HDR Latency Histogram.
 * Optimized for nanosecond recording with zero memory allocation in the hot path.
 */
template <uint64_t MaxNs = 100'000'000> // Up to 100ms with nanosecond resolution
class alignas(64) LatencyHistogram {
private:
    static constexpr size_t NUM_BUCKETS = 100'000; // 0ns - 100,000ns direct indexing
    alignas(64) uint32_t direct_buckets_[NUM_BUCKETS]{};
    alignas(64) uint32_t overflow_count_{0};
    
    alignas(64) uint64_t total_samples_{0};
    alignas(64) uint64_t total_ns_{0};
    alignas(64) uint64_t min_ns_{UINT64_MAX};
    alignas(64) uint64_t max_ns_{0};

public:
    LatencyHistogram() = default;

    FORCE_INLINE void record_cycles(uint64_t start_tsc, uint64_t end_tsc) {
        if (end_tsc <= start_tsc) return;
        uint64_t cycles = end_tsc - start_tsc;
        uint64_t ns = static_cast<uint64_t>(TscClock::instance().cycles_to_ns(cycles));
        record_ns(ns);
    }

    FORCE_INLINE void record_ns(uint64_t ns) {
        total_samples_++;
        total_ns_ += ns;
        if (ns < min_ns_) min_ns_ = ns;
        if (ns > max_ns_) max_ns_ = ns;

        if (ns < NUM_BUCKETS) [[likely]] {
            direct_buckets_[ns]++;
        } else {
            overflow_count_++;
        }
    }

    struct Stats {
        uint64_t samples;
        double min_ns;
        double mean_ns;
        double p50_ns;
        double p90_ns;
        double p99_ns;
        double p99_9_ns;
        double p99_99_ns;
        double max_ns;
    };

    Stats compute_stats() const {
        Stats s{};
        s.samples = total_samples_;
        if (total_samples_ == 0) return s;

        s.min_ns = static_cast<double>(min_ns_);
        s.max_ns = static_cast<double>(max_ns_);
        s.mean_ns = static_cast<double>(total_ns_) / total_samples_;

        uint64_t rank_p50 = static_cast<uint64_t>(total_samples_ * 0.50);
        uint64_t rank_p90 = static_cast<uint64_t>(total_samples_ * 0.90);
        uint64_t rank_p99 = static_cast<uint64_t>(total_samples_ * 0.99);
        uint64_t rank_p99_9 = static_cast<uint64_t>(total_samples_ * 0.999);
        uint64_t rank_p99_99 = static_cast<uint64_t>(total_samples_ * 0.9999);

        uint64_t accum = 0;
        for (size_t i = 0; i < NUM_BUCKETS; ++i) {
            accum += direct_buckets_[i];
            if (!s.p50_ns && accum >= rank_p50) s.p50_ns = static_cast<double>(i);
            if (!s.p90_ns && accum >= rank_p90) s.p90_ns = static_cast<double>(i);
            if (!s.p99_ns && accum >= rank_p99) s.p99_ns = static_cast<double>(i);
            if (!s.p99_9_ns && accum >= rank_p99_9) s.p99_9_ns = static_cast<double>(i);
            if (!s.p99_99_ns && accum >= rank_p99_99) {
                s.p99_99_ns = static_cast<double>(i);
                break;
            }
        }

        if (!s.p99_99_ns) s.p99_99_ns = s.max_ns;
        if (!s.p99_9_ns) s.p99_9_ns = s.max_ns;
        if (!s.p99_ns) s.p99_ns = s.max_ns;
        if (!s.p90_ns) s.p90_ns = s.max_ns;
        if (!s.p50_ns) s.p50_ns = s.mean_ns;

        return s;
    }

    void print(const std::string& title) const {
        Stats s = compute_stats();
        std::cout << "\n=================================================================\n";
        std::cout << "  LATENCY BENCHMARK: " << title << "\n";
        std::cout << "=================================================================\n";
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "  Samples Count:    " << std::setw(12) << s.samples << "\n";
        std::cout << "  Min Latency:      " << std::setw(12) << s.min_ns << " ns\n";
        std::cout << "  Mean (Average):   " << std::setw(12) << s.mean_ns << " ns\n";
        std::cout << "  ---------------------------------------------------------------\n";
        std::cout << "  p50 (Median):     " << std::setw(12) << s.p50_ns << " ns\n";
        std::cout << "  p90:              " << std::setw(12) << s.p90_ns << " ns\n";
        std::cout << "  p99:              " << std::setw(12) << s.p99_ns << " ns\n";
        std::cout << "  p99.9:            " << std::setw(12) << s.p99_9_ns << " ns\n";
        std::cout << "  p99.99:           " << std::setw(12) << s.p99_99_ns << " ns\n";
        std::cout << "  Max (Worst tail): " << std::setw(12) << s.max_ns << " ns\n";
        std::cout << "=================================================================\n\n";
    }

    void reset() {
        std::fill(std::begin(direct_buckets_), std::end(direct_buckets_), 0);
        overflow_count_ = 0;
        total_samples_ = 0;
        total_ns_ = 0;
        min_ns_ = UINT64_MAX;
        max_ns_ = 0;
    }
};

/**
 * Fixed-size Circular Pre-allocated Event Trace Buffer
 * Allows recording timestamps and queue depths across pipeline stages with ZERO allocations.
 */
struct alignas(64) LatencyTraceRecord {
    uint64_t t_wire_arrival_tsc;
    uint64_t t_parsed_tsc;
    uint64_t t_book_updated_tsc;
    uint64_t t_order_generated_tsc;
    uint32_t queue_depth;
    uint16_t stock_locate;
    char msg_type;
};

template <size_t Capacity = 1'000'000>
class alignas(64) LatencyTraceBuffer {
private:
    std::vector<LatencyTraceRecord> records_;
    size_t count_{0};

public:
    LatencyTraceBuffer() {
        records_.resize(Capacity);
    }

    FORCE_INLINE void record(const LatencyTraceRecord& rec) {
        if (count_ < Capacity) [[likely]] {
            records_[count_++] = rec;
        }
    }

    const std::vector<LatencyTraceRecord>& records() const { return records_; }
    size_t count() const { return count_; }
    void clear() { count_ = 0; }
};

} // namespace metrics
