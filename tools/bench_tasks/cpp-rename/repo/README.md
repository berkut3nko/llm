# vecdemo

Small 2D vector and collision helpers.

- `Vec2::len()` returns the length, `Vec2::len2()` the squared length (use it for comparisons).
- `distance`, `overlaps` and `clampSpeed` live in `src/physics.hpp`.

Build and test:

```
cmake -S . -B build
cmake --build build
ctest --test-dir build
```
