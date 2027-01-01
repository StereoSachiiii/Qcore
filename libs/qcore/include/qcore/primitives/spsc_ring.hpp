#pragma once

#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include <qcore/concepts.hpp>
#include <qcore/types.hpp>

namespace qcore::primitives {

    template <qcore::RingElement T, std::size_t N>
        requires qcore::PowerOfTwo<N>

    class spsc_ring {
        private:

            // Raw, properly aligned storage for a single T to avoid upfront default
            // construction and keep placement new/destruction well-defined.
            struct alignas(T) slot_storage {
                std::byte bytes[sizeof(T)];
            };

            //consumer-owned cache line
            alignas(cache_line_size) std::atomic<std::size_t> m_head{};
            std::size_t m_cached_tail{};

            //producer-owned cache line
            alignas(cache_line_size) std::atomic<std::size_t> m_tail{};
            std::size_t m_cached_head{};

            //shared storage
            alignas(cache_line_size) std::array<slot_storage, N> m_data{};

            static constexpr std::size_t mask = N-1;

            T* ptr_at(std::size_t index) noexcept {
                return std::launder(reinterpret_cast<T*>(m_data[index & mask].bytes));
            }

            const T* ptr_at(std::size_t index) const noexcept {
                return std::launder(reinterpret_cast<const T*>(m_data[index & mask].bytes));
            }

            void* raw_at(std::size_t index) noexcept {
                return static_cast<void*>(m_data[index & mask].bytes);
            }

        public:

            static constexpr std::size_t capacity() {return N;}

            spsc_ring() = default;
            spsc_ring(const spsc_ring&) = delete;
            spsc_ring& operator=(const spsc_ring&) = delete;
            spsc_ring(spsc_ring&&) = delete;
            spsc_ring& operator=(spsc_ring&&) = delete;

            ~spsc_ring() {
            const std::size_t tail = m_tail.load(std::memory_order_acquire);
            for (std::size_t head = m_head.load(std::memory_order_acquire); head != tail; ++head) {
                std::destroy_at(ptr_at(head));
            }
            }

            //producer
            template <typename... Args>
                requires std::constructible_from<T, Args...>
            bool try_emplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>){
                auto tail = m_tail.load(std::memory_order_relaxed);
                
                if((tail - m_cached_head) == N){
                    m_cached_head = m_head.load(std::memory_order_acquire);  
                    if((tail - m_cached_head)==N){
                        return false;
                    }
                }
                ::new (raw_at(tail)) T(std::forward<Args>(args)...);
                m_tail.store(++tail, std::memory_order_release);
                return true;
            }

            // Producer thread only
            bool try_push(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
                return try_emplace(value);
            }

            bool try_push(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
                return try_emplace(std::move(value));
            }

            //consumer 
            bool try_pop(T& out) noexcept(
            std::is_nothrow_move_assignable_v<T> && std::is_nothrow_destructible_v<T>) {
            const std::size_t head = m_head.load(std::memory_order_relaxed);
            if (head == m_cached_tail) {
                m_cached_tail = m_tail.load(std::memory_order_acquire);
                if (head == m_cached_tail) {
                    return false;
                }
            }

            T* elem = ptr_at(head);
            out = std::move(*elem);
            std::destroy_at(elem);
            m_head.store(head + 1, std::memory_order_release);
            return true;
        }

    };
    
}   // namespace qcore::primitives