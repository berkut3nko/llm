#include <cstdio>

#include "inventory.hpp"

static int fails = 0;
#define EXPECT(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++fails; } } while (0)

int main() {
    Inventory inv;
    inv.add("bolt", 10);
    inv.add("nut", 4);
    EXPECT(inv.count("bolt") == 10);
    EXPECT(inv.total() == 14);
    EXPECT(inv.remove("bolt", 3));
    EXPECT(inv.count("bolt") == 7);
    EXPECT(!inv.remove("nut", 5));
    EXPECT(inv.count("nut") == 4);
    EXPECT(report(inv) == "bolt: 7\nnut: 4\n");
    std::printf(fails ? "FAILED\n" : "passed\n");
    return fails ? 1 : 0;
}
