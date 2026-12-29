#include "common/controller_normalization.hpp"

#include <cmath>

namespace archstreamer {

std::int16_t normalize_axis(std::int16_t value, std::int16_t deadzone) {
    if (std::abs(static_cast<int>(value)) <= deadzone) {
        return 0;
    }

    return value;
}

StickValue normalize_stick(std::int16_t x, std::int16_t y, std::int16_t deadzone) {
    const double fx = std::max(static_cast<int>(x), -static_cast<int>(ControllerAxisMax)) /
                      static_cast<double>(ControllerAxisMax);
    const double fy = std::max(static_cast<int>(y), -static_cast<int>(ControllerAxisMax)) /
                      static_cast<double>(ControllerAxisMax);
    const double dz = static_cast<double>(deadzone) / ControllerAxisMax;
    const double magnitude = std::hypot(fx, fy);
    if (magnitude <= dz || dz >= 1.0) {
        return {};
    }
    const double scaled = std::min(1.0, (magnitude - dz) / (1.0 - dz));
    const double factor = scaled / magnitude;
    const auto to_axis = [&](double v) {
        const long out = std::lround(v * factor * ControllerAxisMax);
        return static_cast<std::int16_t>(std::clamp<long>(out, -ControllerAxisMax, ControllerAxisMax));
    };
    return {to_axis(fx), to_axis(fy)};
}

std::uint16_t normalize_trigger(std::int16_t value, std::int16_t deadzone) {
    if (value <= deadzone) {
        return 0;
    }

    const auto clamped = std::clamp(static_cast<int>(value), 0, static_cast<int>(ControllerAxisMax));
    return static_cast<std::uint16_t>((static_cast<std::uint32_t>(clamped) * UINT16_MAX) / ControllerAxisMax);
}

} // namespace archstreamer
