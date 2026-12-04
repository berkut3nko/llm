#include "inventory.hpp"

#include <numeric>

void Inventory::add(const std::string& name, int qty) { items_[name] += qty; }

bool Inventory::remove(const std::string& name, int qty) {
    auto it = items_.find(name);
    if (it == items_.end() || it->second < qty) return false;
    it->second -= qty;
    if (it->second == 0) items_.erase(it);
    return true;
}

int Inventory::count(const std::string& name) const {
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
