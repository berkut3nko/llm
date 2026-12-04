#pragma once
#include "vec2.hpp"

struct Circle {
    Vec2 c;
    float r = 1.0f;
};

float distance(Vec2 a, Vec2 b);
bool overlaps(const Circle& a, const Circle& b);
Vec2 clampSpeed(Vec2 v, float maxSpeed);
