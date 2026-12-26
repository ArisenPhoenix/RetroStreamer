// Controller mapping families and the document they are saved in.
// Links only archstreamer_core.
#include "common/controller_button_map.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

using namespace archstreamer;
using Family = ControllerMapFamily;

namespace {

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

} // namespace

int main() {
    try {
        for (std::size_t i = 0; i < ControllerMapFamilyCount; ++i) {
            const auto family = static_cast<Family>(i);
            require(controller_map_family_from_id(controller_map_family_id(family)) == family,
                    "family " + std::to_string(i) + " keeps its id");
        }
        for (const auto& [key, family] : {
                 std::pair{"gamecube", Family::GameCube}, {"wii", Family::GameCube}, {"n64", Family::N64},
                 {"snes", Family::Snes}, {"nes", Family::Snes}, {"gba", Family::Gba}, {"ps2", Family::Psx},
                 {"sega-8-16", Family::Standard}}) {
            require(controller_map_family_from_system_key(key) == family, std::string("family for ") + key);
        }

        // Saved before these systems had their own mapping.
        const auto old = controller_map_document_from_json(
            R"({"version":1,"families":{"standard":{"swap_nw":true,"r2":"ff"},"switch":{"swap_se":true}}})");
        require(old.has_value(), "old document loads");
        for (const auto family : {Family::GameCube, Family::N64, Family::Snes}) {
            require(old->profile(family).swap_nw && old->profile(family).r2 == ControllerMapAction::FastForward,
                    "a new family starts from Standard");
        }
        require(old->profile(Family::Psx).identity(), "a family that always had its own does not");

        auto edited = *old;
        edited.profile(Family::GameCube) = {};
        edited.profile(Family::GameCube).l = ControllerMapAction::R;
        const auto again = controller_map_document_from_json(controller_map_document_to_json(edited));
        require(again.has_value() && !again->profile(Family::GameCube).swap_nw &&
                    again->profile(Family::GameCube).l == ControllerMapAction::R &&
                    again->profile(Family::N64).swap_nw,
                "an edited family is its own from then on");
        std::cout << "controller button map tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
