#pragma once

#include <concepts>
#include <cstddef>
#include <type_traits>

namespace qcore {

template <typename T>
concept RingElement =
    std::is_trivially_copyable_v<T> &&
    std::is_trivially_destructible_v<T> &&
    std::default_initializable<T> &&
    !std::is_pointer_v<T>;

template <std::size_t N>
concept PowerOfTwo = (N > 0) && ((N & (N - 1)) == 0);

} // namespace qcore