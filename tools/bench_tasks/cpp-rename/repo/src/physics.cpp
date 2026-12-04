#include "physics.hpp"

float distance(Vec2 a, Vec2 b) { return (a - b).len(); }

bool overlaps(const Circle& a, const Circle& b) {
    float r = a.r + b.r;
    return (a.c - b.c).len2() <= r * r;
}

Vec2 clampSpeed(Vec2 v, float maxSpeed) {
    if (v.len2() > maxSpeed * maxSpeed) return v.normalized() * maxSpeed;
    return v;
}
