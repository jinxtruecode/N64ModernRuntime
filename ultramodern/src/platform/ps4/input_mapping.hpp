#ifndef __ULTRAMODERN_PLATFORM_PS4_INPUT_MAPPING_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_INPUT_MAPPING_HPP__

#include <cstdint>

#include "ultramodern/platform/ps4.hpp"

namespace ultramodern::platform::ps4::detail {
    struct N64InputState {
        uint16_t buttons;
        float stick_x;
        float stick_y;
    };

    // Evaluates the configured PS4 -> N64 binding table of ONE player (0..3)
    // against one frame of raw sources. Each player has its own table so P1's
    // and P2's remaps are independent.
    N64InputState map_pad_input(const ultramodern::platform::ps4::PadInputState& state,
                                int player);
}

#endif
