#include <cmath>
#include <cstdio>

#include "physics.hpp"

static int fails = 0;
#define EXPECT(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++fails; } } while (0)

static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

int main() {
    Vec2 v{3.0f, 4.0f};
    EXPECT(near(v.len(), 5.0f));
    EXPECT(near(v.len2(), 25.0f));
    EXPECT(near(v.normalized().len(), 1.0f));
    EXPECT(near(distance({1, 1}, {4, 5}), 5.0f));
    EXPECT(overlaps({{0, 0}, 1.0f}, {{1.5f, 0}, 0.6f}));
    EXPECT(!overlaps({{0, 0}, 1.0f}, {{3, 0}, 1.0f}));
    EXPECT(near(clampSpeed(v, 2.5f).len(), 2.5f));
    std::printf(fails ? "FAILED\n" : "passed\n");
    return fails ? 1 : 0;
}
