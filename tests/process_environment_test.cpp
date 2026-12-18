// Links only archstreamer_contracts, so it also proves that library stands alone.
#include "host/contracts/launch.hpp"

#include <algorithm>
#include <iostream>
#include <optional>
#include <string>

using namespace archstreamer;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

std::optional<std::string> value_of(const ProcessEnvironment& env, const std::string& key) {
    for (const auto& [name, value] : env.entries) {
        if (name == key) {
            return value;
        }
    }
    return std::nullopt;
}

bool is_unset(const ProcessEnvironment& env, const std::string& key) {
    return std::count(env.unset.begin(), env.unset.end(), key) == 1;
}

} // namespace

int main() {
    ProcessEnvironment env;
    env.set("DISPLAY", ":0");
    env.set("DISPLAY", ":99");
    check(env.entries.size() == 1 && value_of(env, "DISPLAY") == ":99",
          "setting a key twice keeps one entry with the last value");

    env.add_unset("WAYLAND_DISPLAY");
    env.add_unset("WAYLAND_DISPLAY");
    check(is_unset(env, "WAYLAND_DISPLAY"), "a key is listed for unsetting once");

    env.clear_var("DISPLAY");
    check(!value_of(env, "DISPLAY").has_value() && is_unset(env, "DISPLAY"),
          "clearing a key drops its value and unsets it in the child");

    ProcessEnvironment base;
    base.set("A", "base");
    base.set("B", "base");
    ProcessEnvironment layer;
    layer.set("B", "layer");
    layer.add_unset("C");
    base.merge(layer);
    base.merge_pairs({{"A", "pairs"}, {"D", "pairs"}});
    check(value_of(base, "A") == "pairs" && value_of(base, "B") == "layer" &&
              value_of(base, "D") == "pairs" && base.entries.size() == 3,
          "later layers win and do not duplicate keys");
    check(is_unset(base, "C"), "merging carries unset keys over");

    if (failures == 0) {
        std::cout << "process environment: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
