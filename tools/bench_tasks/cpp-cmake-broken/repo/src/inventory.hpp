#pragma once
#include <map>
#include <string>
#include <vector>

class Inventory {
public:
    // Adds qty (> 0) items of a kind.
    void add(const std::string& name, int qty);
    // Removes qty items. Returns false and changes nothing when fewer than qty are in stock.
    bool remove(const std::string& name, int qty);
    // Items in stock of one kind; 0 for an unknown kind.
    int count(const std::string& name) const;
    // Items in stock over all kinds.
    int total() const;
    // Kinds with at least one item, sorted by name.
    std::vector<std::string> kinds() const;

private:
    std::map<std::string, int> items_;
};

// One line per kind, "name: count", sorted by name.
std::string report(const Inventory& inv);
