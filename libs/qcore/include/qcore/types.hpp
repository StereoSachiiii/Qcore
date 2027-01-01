#pragma once

#include <cstddef>
#include <new>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winterference-size"
#endif

#if defined(__cpp_lib_hardware_interference_size)
    inline constexpr std::size_t cache_line_size = std::hardware_destructive_interference_size;
#else
    inline constexpr std::size_t cache_line_size = 64;
#endif

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif