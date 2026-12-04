#pragma once

struct Vec2 {
    float x = 0.0f;
    float y = 0.0f;

    float len() const;    // Euclidean length
    float len2() const;   // squared length, cheaper when only comparing
    Vec2 normalized() const;
};

Vec2 operator+(Vec2 a, Vec2 b);
Vec2 operator-(Vec2 a, Vec2 b);
Vec2 operator*(Vec2 a, float s);
