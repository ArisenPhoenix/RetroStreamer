#include "host/catalog/saves/save_store.hpp"

#include "host/catalog/saves/save_format.hpp"

#include <stdexcept>
#include <system_error>

namespace archstreamer::saves {
namespace {

/** Stands in for the ways that are still a SaveFormat. */
class FormatStore final : public SaveStore {
public:
    explicit FormatStore(const SaveFormat& format) : format_(format) {}

    std::string_view kind() const override { return format_.kind; }

    void list(
        std::vector<SaveGameEntry>& out,
        const SaveUser& user,
        const SaveNameHints& hints,
        GameMetaStore* meta) const override {
        format_.list(out, user.name, user.directory, hints, meta);
    }

    /** Not known yet; catalog_ops.cpp still renames these itself. */
    std::vector<std::filesystem::path> find(const SaveUser&, const std::string&) const override {
        return {};
    }

    void remove(const SaveUser& user, const std::string& key) const override {
        format_.delete_game(user.name, user.directory, key);
    }

    void clear_system(const SaveUser& user) const override {
        if (format_.clear_system != nullptr) {
            format_.clear_system(user.name, user.directory);
        }
    }

    void learn_titles(const std::filesystem::path& save_root) const override {
        if (format_.learn_titles != nullptr) {
            format_.learn_titles(save_root);
        }
    }

private:
    const SaveFormat& format_;
};

} // namespace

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
    static const FormatStore ps2{kPs2Saves};
    static const FormatStore gamecube{kGameCubeSaves};
    static const FormatStore wii{kWiiSaves};
    static const FormatStore files{kFileSaves};
    static const std::vector<const SaveStore*> stores{&switch_saves(), &ps2, &gamecube, &wii, &files};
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
