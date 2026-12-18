#include "host/catalog/save_entry.hpp"

namespace archstreamer {

std::string save_system_label(std::string_view system_key) {
    if (system_key == "switch") {
        return "Nintendo Switch";
    }
    if (system_key == "ps2") {
        return "PlayStation 2";
    }
    if (system_key == "ps1") {
        return "PlayStation";
    }
    if (system_key == "nds") {
        return "Nintendo DS";
    }
    if (system_key == "gba") {
        return "Game Boy Advance";
    }
    if (system_key == "gb" || system_key == "gbc" || system_key == "gb-gbc") {
        return "Game Boy / Color";
    }
    if (system_key == "snes") {
        return "SNES";
    }
    if (system_key == "nes") {
        return "NES";
    }
    if (system_key == "n64") {
        return "Nintendo 64";
    }
    if (system_key == "gamecube") {
        return "GameCube";
    }
    if (system_key == "wii") {
        return "Wii";
    }
    if (system_key == "3ds") {
        return "Nintendo 3DS";
    }
    if (system_key == "psp") {
        return "PSP";
    }
    if (system_key == "sega-8-16") {
        return "Sega 8/16-bit";
    }
    if (system_key == "other" || system_key.empty()) {
        return "Other";
    }
    return std::string(system_key);
}

std::string normalize_save_browser_system_key(std::string_view system_key) {
    if (system_key == "gb" || system_key == "gbc" || system_key == "gb-gbc") {
        return "gb-gbc";
    }
    return std::string(system_key);
}

} // namespace archstreamer
