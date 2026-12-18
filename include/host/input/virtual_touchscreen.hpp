#pragma once

#include "common/protocol.hpp"

#include <cstdint>
#include <optional>

namespace archstreamer {

/**
 * A touchscreen plugged into the running emulator, if its system has one.
 *
 * Each system with touch implements this next to its other emulator code and
 * converts positions to its own pixels. Sessions and the input router only know
 * this interface. Destroying it disconnects it.
 */
class VirtualTouchscreen {
public:
    virtual ~VirtualTouchscreen() = default;

    /** Put the stylus down or move it. 0..65535 across the touch area each way. */
    virtual bool touch(std::uint16_t x, std::uint16_t y) = 0;
    /** Lift the stylus. */
    virtual bool release() = 0;
    /**
     * Where the touch area is in the picture right now; nullopt when unknown.
     * The message to clients still has DS panes; a single-screen system fills
     * only the bottom one.
     */
    virtual std::optional<DsScreenLayout> screen_layout() { return std::nullopt; }
};

} // namespace archstreamer
