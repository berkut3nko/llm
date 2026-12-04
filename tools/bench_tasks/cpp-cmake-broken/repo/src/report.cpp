#include "inventory.hpp"

std::string report(const Inventory& inv) {
    std::string out;
    for (const auto& name : inv.kinds()) out += name + ": " + std::to_string(inv.count(name)) + "\n";
    return out;
}
