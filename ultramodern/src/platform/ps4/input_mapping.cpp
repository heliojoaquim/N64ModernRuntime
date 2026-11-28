#include "input_mapping.hpp"

#include <algorithm>
#include <cmath>

namespace {
constexpr int32_t kStickDeadzone = 8000;

constexpr uint16_t kN64A = 0x8000;
constexpr uint16_t kN64B = 0x4000;
constexpr uint16_t kN64Z = 0x2000;
constexpr uint16_t kN64Start = 0x1000;
constexpr uint16_t kN64Up = 0x0800;
constexpr uint16_t kN64Down = 0x0400;
constexpr uint16_t kN64Left = 0x0200;
constexpr uint16_t kN64Right = 0x0100;
constexpr uint16_t kN64L = 0x0020;
constexpr uint16_t kN64R = 0x0010;
constexpr uint16_t kN64CUp = 0x0008;
constexpr uint16_t kN64CDown = 0x0004;
constexpr uint16_t kN64CLeft = 0x0002;
constexpr uint16_t kN64CRight = 0x0001;

int32_t axis_value(uint8_t value) {
    return (static_cast<int32_t>(value) - 128) * 256;
}
}

ultramodern::platform::ps4::detail::N64InputState
ultramodern::platform::ps4::detail::map_pad_input(const PadInputState& state) {
    uint16_t buttons = 0;
    if (state.cross) buttons |= kN64A;
    if (state.circle) buttons |= kN64B;
    if (state.options) buttons |= kN64Start;
    if (state.up) buttons |= kN64Up;
    if (state.down) buttons |= kN64Down;
    if (state.left) buttons |= kN64Left;
    if (state.right) buttons |= kN64Right;
    if (state.l1) buttons |= kN64L;
    if (state.r1) buttons |= kN64R;
    if (state.l2 || state.r2 ||
        state.l2_pressure >= 0x80 || state.r2_pressure >= 0x80) {
        buttons |= kN64Z;
    }

    const int32_t left_x = axis_value(state.left_x);
    const int32_t left_y = axis_value(state.left_y);
    const float magnitude = std::hypot(
        static_cast<float>(left_x), static_cast<float>(left_y));
    float stick_x = 0.0f;
    float stick_y = 0.0f;
    if (magnitude > static_cast<float>(kStickDeadzone)) {
        const float output_magnitude = std::min(
            (magnitude - static_cast<float>(kStickDeadzone)) /
                (32767.0f - static_cast<float>(kStickDeadzone)),
            1.0f);
        stick_x = (static_cast<float>(left_x) / magnitude) * output_magnitude;
        stick_y = (-static_cast<float>(left_y) / magnitude) * output_magnitude;
    }

    const int32_t right_x = axis_value(state.right_x);
    const int32_t right_y = axis_value(state.right_y);
    if (right_y < -kStickDeadzone) buttons |= kN64CUp;
    if (right_y > kStickDeadzone) buttons |= kN64CDown;
    if (right_x < -kStickDeadzone) buttons |= kN64CLeft;
    if (right_x > kStickDeadzone) buttons |= kN64CRight;

    return {buttons, stick_x, stick_y};
}
