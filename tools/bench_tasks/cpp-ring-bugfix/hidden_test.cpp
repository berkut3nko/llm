// Hidden cases for the ring buffer task. Built by check.py against the worker's ring.hpp.
#include <iostream>
#include <stdexcept>
#include <string>

#include "ring.hpp"

static int fails = 0;
#define EXPECT(c) do { if (!(c)) { std::cout << "FAIL line " << __LINE__ << ": " #c "\n"; ++fails; } } while (0)

template <typename F>
static bool throws(F f) {
    try { f(); } catch (const std::out_of_range&) { return true; }
    return false;
}

int main() {
    RingBuffer<int, 3> a;
    EXPECT(a.empty() && a.size() == 0);
    EXPECT(throws([&] { a.pop(); }));
    EXPECT(throws([&] { (void)a[0]; }));
    a.push(10);
    EXPECT(a[0] == 10 && a.size() == 1);
    EXPECT(a.pop() == 10 && a.empty());
    for (int i = 1; i <= 7; ++i) a.push(i);  // keeps 5 6 7
    EXPECT(a.full() && a[0] == 5 && a[1] == 6 && a[2] == 7);
    EXPECT(throws([&] { (void)a[3]; }));
    EXPECT(a.pop() == 5 && a.pop() == 6);
    a.push(8);
    a.push(9);
    EXPECT(a[0] == 7 && a[1] == 8 && a[2] == 9);
    EXPECT(a.pop() == 7 && a.pop() == 8 && a.pop() == 9 && a.empty());

    RingBuffer<std::string, 1> one;
    one.push("x");
    one.push("y");
    EXPECT(one.size() == 1 && one[0] == "y" && one.pop() == "y");

    RingBuffer<int, 5> b;  // interleaved pushes and pops across the wrap point
    int next_in = 0;  // values are consecutive, so the oldest one is next_in - size()
    for (int round = 0; round < 40; ++round) {
        b.push(next_in++);
        if (round % 3 == 2) {
            int oldest = next_in - static_cast<int>(b.size());
            EXPECT(b.pop() == oldest);
        }
        EXPECT(b[0] == next_in - static_cast<int>(b.size()));
        EXPECT(b[b.size() - 1] == next_in - 1);
    }
    std::cout << (fails ? "hidden test FAILED" : "hidden test passed") << "\n";
    return fails ? 1 : 0;
}
