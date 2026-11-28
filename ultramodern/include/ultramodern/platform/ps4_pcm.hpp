#ifndef __ULTRAMODERN_PLATFORM_PS4_PCM_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_PCM_HPP__

#include <cstdint>

namespace ultramodern::platform::ps4 {
    inline void reorder_n64_stereo_frame(const int16_t* input, int16_t* output) {
        output[0] = input[1];
        output[1] = input[0];
    }
}

#endif
