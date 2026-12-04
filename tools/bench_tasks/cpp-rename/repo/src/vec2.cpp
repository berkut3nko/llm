#include "vec2.hpp"

#include <cmath>

float Vec2::len2() const { return x * x + y * y; }

float Vec2::len() const { return std::sqrt(len2()); }

Vec2 Vec2::normalized() const {
    float l = len();
    if (l == 0.0f) return {};
    return {x / l, y / l};
}

Vec2 operator+(Vec2 a, Vec2 b) { return {a.x + b.x, a.y + b.y}; }
Vec2 operator-(Vec2 a, Vec2 b) { return {a.x - b.x, a.y - b.y}; }
Vec2 operator*(Vec2 a, float s) { return {a.x * s, a.y * s}; }
