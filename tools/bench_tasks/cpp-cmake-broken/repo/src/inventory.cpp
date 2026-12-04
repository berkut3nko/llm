#include "inventory.hpp"

void Inventory::add(const std::string& name, int qty) { items_[name] += qty; }

bool Inventory::remove(const std::string& name, int qty) {
    items_[name] -= qty;
    return true;
}

int Inventory::count(std::string name) {
    auto it = items_.find(name);
    return it == items_.end() ? 0 : it->second;
}

int Inventory::total() const {
    return std::accumulate(items_.begin(), items_.end(), 0,
                           [](int sum, const auto& kv) { return sum + kv.second; });
}

std::vector<std::string> Inventory::kinds() const {
    std::vector<std::string> out;
    for (const auto& [name, qty] : items_) out.push_back(name);
    return out;
}
