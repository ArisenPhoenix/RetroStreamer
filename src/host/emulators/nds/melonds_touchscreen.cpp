#include "host/emulators/nds/melonds_touchscreen.hpp"

#include "common/ds_touch_mapping.hpp"

#include <utility>

namespace archstreamer {

MelonDsTouchscreen::MelonDsTouchscreen(std::string ctrl_server_name)
    : ctrl_(std::move(ctrl_server_name)) {}

bool MelonDsTouchscreen::touch(std::uint16_t x, std::uint16_t y) {
    std::uint16_t ds_x = 0;
    std::uint16_t ds_y = 0;
    ds_coords_from_normalized_u16(x, y, ds_x, ds_y);
    return ctrl_.touch(ds_x, ds_y);
}

bool MelonDsTouchscreen::release() {
    return ctrl_.touch_end();
}

std::optional<DsScreenLayout> MelonDsTouchscreen::screen_layout() {
    DsScreenLayout layout;
    if (!ctrl_.query_screens(layout)) {
        return std::nullopt;
    }
    return layout;
}

} // namespace archstreamer
