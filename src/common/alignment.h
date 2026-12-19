// This file is under the public domain.

#pragma once

#include <cstddef>
#include <type_traits>

template <typename T, typename F>
struct swap_struct_t;

namespace Common {

template <typename T>
[[nodiscard]] constexpr T AlignUp(T value, std::size_t size) {
    static_assert(std::is_unsigned_v<T>, "T must be an unsigned value.");
    auto mod{static_cast<T>(value % size)};
    value -= mod;
    return static_cast<T>(mod == T{0} ? value : value + size);
}

template <typename T>
[[nodiscard]] constexpr T AlignDown(T value, std::size_t size) {
    static_assert(std::is_unsigned_v<T>, "T must be an unsigned value.");
    return static_cast<T>(value - value % size);
}

// Byteswapped values (little-endian fields on a big-endian host) align as their native value
template <typename T, typename F>
[[nodiscard]] constexpr T AlignUp(const swap_struct_t<T, F>& value, std::size_t size) {
    return AlignUp<T>(value.swap(), size);
}

template <typename T, typename F>
[[nodiscard]] constexpr T AlignDown(const swap_struct_t<T, F>& value, std::size_t size) {
    return AlignDown<T>(value.swap(), size);
}

} // namespace Common
