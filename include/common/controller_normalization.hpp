#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace archstreamer {

constexpr std::int16_t DefaultStickDeadzone = 8000;
/** Radius (about 12%) of the dead circle used when a stick's two axes are normalized together. */
constexpr std::int16_t DefaultStickRadialDeadzone = 4000;
constexpr std::int16_t DefaultTriggerDeadzone = 768;
constexpr std::int16_t ControllerAxisMax = 32767;

std::int16_t normalize_axis(std::int16_t value, std::int16_t deadzone = DefaultStickDeadzone);
struct StickValue {
    std::int16_t x = 0;
    std::int16_t y = 0;
};

/**
 * Normalizes one stick as a pair. Inside the dead circle both axes are 0; outside it the
 * magnitude is rescaled so it starts at 0 at the circle's edge and reaches full at the rim,
 * with the direction kept. Gating each axis alone would snap a slight diagonal to a single
 * direction and make small pushes jump straight past the dead zone.
 */
StickValue normalize_stick(std::int16_t x, std::int16_t y,
                           std::int16_t deadzone = DefaultStickRadialDeadzone);
std::uint16_t normalize_trigger(std::int16_t value, std::int16_t deadzone = DefaultTriggerDeadzone);

} // namespace archstreamer
