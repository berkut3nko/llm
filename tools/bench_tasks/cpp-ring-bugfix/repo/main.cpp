// Self-test for RingBuffer. Build: g++ -std=c++20 main.cpp -o ring.exe
#include <iostream>

#include "ring.hpp"

static int fails = 0;

static void expect(bool ok, const char* what) {
    if (!ok) {
        std::cout << "FAIL: " << what << "\n";
        ++fails;
    }
}

int main() {
    RingBuffer<int, 4> r;
    r.push(1);
    r.push(2);
    r.push(3);
    expect(r.size() == 3, "size after 3 pushes");
    expect(r[0] == 1, "oldest is 1");
    expect(r[2] == 3, "newest is 3");
    expect(r.pop() == 1, "pop returns 1");
    r.push(4);
    r.push(5);
    r.push(6);  // full: overwrites 2
    expect(r.full(), "full after wrap");
    expect(r[0] == 3 && r[3] == 6, "order after wrap is 3 4 5 6");
    expect(r.pop() == 3, "pop after wrap returns 3");
    std::cout << (fails ? "self-test FAILED" : "self-test passed") << "\n";
    return fails ? 1 : 0;
}
