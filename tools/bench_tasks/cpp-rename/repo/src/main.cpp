#include <cstdio>
#include <cstring>

#include "physics.hpp"

int main(int argc, char** argv) {
    const char* name = argc > 1 ? argv[1] : "demo";
    std::size_t len = std::strlen(name);
    Vec2 v{3.0f, 4.0f};
    std::printf("%s (%zu chars): |v| = %.1f, |v|^2 = %.1f\n", name, len, v.len(), v.len2());
    Vec2 slow = clampSpeed(v, 2.5f);
    std::printf("clamped: (%.2f, %.2f), distance to origin %.2f\n", slow.x, slow.y, distance(slow, {}));
    return 0;
}
