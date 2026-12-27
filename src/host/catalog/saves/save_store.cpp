#include "host/catalog/saves/save_store.hpp"

#include "host/catalog/saves/save_helpers.hpp"

#include <stdexcept>
#include <system_error>

namespace archstreamer::saves {
void SaveStore::remove(const SaveUser& user, const std::string& key) const {
    for (const auto& path : find(user, key)) {
        remove_path_best_effort(path);
    }
}

void SaveStore::rename(
    const SaveUser& user,
    const std::string& old_stem,
    const std::string& new_stem,
    std::vector<std::string>& effects) const {
    for (const auto& from : find(user, old_stem)) {
        const auto name = from.filename().string();
        if (to_lower(name).rfind(to_lower(old_stem), 0) != 0) {
            throw std::logic_error("a save that is not named after its game needs its own rename()");
        }
        const auto to = from.parent_path() / (new_stem + name.substr(old_stem.size()));
        std::error_code ec;
        if (!std::filesystem::exists(from, ec)) {
            continue;
        }
        if (std::filesystem::exists(to, ec)) {
            effects.push_back("skip rename (target exists): " + from.string() + " → " + to.string());
            continue;
        }
        std::filesystem::rename(from, to, ec);
        effects.push_back(
            (ec ? "rename failed: " : "renamed: ") + from.string() + " → " + to.string()
            + (ec ? " (" + ec.message() + ")" : ""));
    }
}

const std::vector<const SaveStore*>& save_stores() {
    static const std::vector<const SaveStore*> stores{
        &switch_saves(), &ps2_saves(), &gamecube_saves(), &wii_saves(), &file_saves()};
    return stores;
}

const SaveStore* find_save_store(std::string_view kind) {
    for (const auto* store : save_stores()) {
        if (store->kind() == kind) {
            return store;
        }
    }
    return nullptr;
}

} // namespace archstreamer::saves
