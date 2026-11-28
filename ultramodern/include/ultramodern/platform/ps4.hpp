#ifndef __ULTRAMODERN_PLATFORM_PS4_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_HPP__

#include "ultramodern/input.hpp"
#include "ultramodern/ultramodern.hpp"

namespace ultramodern::platform::ps4 {
    audio_callbacks_t audio_callbacks();
    input::callbacks_t input_callbacks();
    void shutdown();
}

#endif
