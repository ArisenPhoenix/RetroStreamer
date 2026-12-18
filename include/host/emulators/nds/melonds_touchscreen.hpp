#pragma once

#include "host/emulator_ipc/melonds_ctrl_client.hpp"
#include "host/input/virtual_touchscreen.hpp"

#include <string>

namespace archstreamer {

/** DS stylus, delivered over the patched melonDS control socket. */
class MelonDsTouchscreen final : public VirtualTouchscreen {
public:
    explicit MelonDsTouchscreen(std::string ctrl_server_name);

    bool touch(std::uint16_t x, std::uint16_t y) override;
    bool release() override;
    std::optional<DsScreenLayout> screen_layout() override;

private:
    MelonDsCtrlClient ctrl_;
};

} // namespace archstreamer
