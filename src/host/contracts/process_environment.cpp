#include "host/contracts/launch.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace archstreamer {
namespace {

void upsert(
    std::vector<std::pair<std::string, std::string>>& entries,
    std::string key,
    std::string value) {
    for (auto& entry : entries) {
        if (entry.first == key) {
            entry.second = std::move(value);
            return;
        }
    }
    entries.emplace_back(std::move(key), std::move(value));
}

} // namespace

void ProcessEnvironment::set(std::string key, std::string value) {
    upsert(entries, std::move(key), std::move(value));
}

void ProcessEnvironment::add_unset(std::string key) {
    for (const auto& existing : unset) {
        if (existing == key) {
            return;
        }
    }
    unset.push_back(std::move(key));
}

void ProcessEnvironment::clear_var(const std::string& key) {
    add_unset(key);
    entries.erase(
        std::remove_if(
            entries.begin(),
            entries.end(),
            [&](const auto& entry) { return entry.first == key; }),
        entries.end());
}

void ProcessEnvironment::merge(const ProcessEnvironment& other) {
    for (const auto& key : other.unset) {
        add_unset(key);
    }
    for (const auto& [key, value] : other.entries) {
        upsert(entries, key, value);
    }
}

void ProcessEnvironment::merge_pairs(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
    for (const auto& [key, value] : pairs) {
        upsert(entries, key, value);
    }
}

} // namespace archstreamer
