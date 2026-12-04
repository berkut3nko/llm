// Hidden check for the rename task: only the new names may exist.
#include <cmath>
#include <cstdio>
#include <type_traits>

#include "physics.hpp"

template <typename T, typename = void> struct has_len : std::false_type {};
template <typename T> struct has_len<T, std::void_t<decltype(std::declval<T>().len())>> : std::true_type {};
template <typename T, typename = void> struct has_len2 : std::false_type {};
template <typename T> struct has_len2<T, std::void_t<decltype(std::declval<T>().len2())>> : std::true_type {};

static_assert(!has_len<Vec2>::value, "Vec2::len() still exists");
static_assert(!has_len2<Vec2>::value, "Vec2::len2() still exists");

int main() {
    Vec2 v{6.0f, 8.0f};
    bool ok = std::fabs(v.length() - 10.0f) < 1e-4f && std::fabs(v.lengthSquared() - 100.0f) < 1e-3f &&
              std::fabs(clampSpeed(v, 1.0f).length() - 1.0f) < 1e-4f &&
              std::fabs(distance({0, 0}, {0, 2}) - 2.0f) < 1e-4f;
    std::printf(ok ? "hidden test passed\n" : "hidden test FAILED\n");
    return ok ? 0 : 1;
}
