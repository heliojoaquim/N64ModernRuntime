#ifndef __ULTRAMODERN_PLATFORM_PS4_INPUT_MAPPING_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_INPUT_MAPPING_HPP__

#include <cstdint>

namespace ultramodern::platform::ps4::detail {
    struct PadInputState {
        bool cross;
        bool circle;
        bool options;
        bool up;
        bool down;
        bool left;
        bool right;
        bool l1;
        bool r1;
        bool l2;
        bool r2;
        bool l3;   // left stick pressed (L3)
        bool r3;   // right stick pressed (R3)
        uint8_t left_x;
        uint8_t left_y;
        uint8_t right_x;
        uint8_t right_y;
        uint8_t l2_pressure;
        uint8_t r2_pressure;
    };

    struct N64InputState {
        uint16_t buttons;
        float stick_x;
        float stick_y;
    };

    N64InputState map_pad_input(const PadInputState& state);
}

#endif
