// Hidden cases for the inventory task, built against the worker's sources.
#include <cstdio>

#include "inventory.hpp"

static int fails = 0;
#define EXPECT(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++fails; } } while (0)

int main() {
    Inventory inv;
    EXPECT(inv.count("ghost") == 0);
    EXPECT(!inv.remove("ghost", 1));
    EXPECT(inv.kinds().empty() && inv.total() == 0);  // a failed remove must not create a kind
    EXPECT(report(inv).empty());
    inv.add("gear", 2);
    EXPECT(inv.remove("gear", 2));
    EXPECT(inv.count("gear") == 0 && inv.total() == 0);
    EXPECT(inv.kinds().empty());                       // kinds() lists only kinds with at least one item
    EXPECT(report(inv).empty());
    inv.add("b", 1);
    inv.add("a", 3);
    EXPECT(!inv.remove("a", 4) && inv.count("a") == 3);
    EXPECT(report(inv) == "a: 3\nb: 1\n");
    const Inventory& ref = inv;
    EXPECT(ref.count("a") == 3);
    std::printf(fails ? "hidden test FAILED\n" : "hidden test passed\n");
    return fails ? 1 : 0;
}
