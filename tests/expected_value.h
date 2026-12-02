#pragma once

#include <concepts>
#include <expected>
#include <utility>

#include <dynamips/macros.h>

// Clang 19 can omit the definition of libstdc++'s expected equality operator
// when the error type is imported from a named module.
template <std::integral T, typename E, std::integral U>
fn value_equals(const std::expected<T, E> &result, U value) -> bool {
  // Promote bool and character operands to integers for std::cmp_equal.
  return result && std::cmp_equal(+*result, +value);
}
