#ifndef __ULTRAMODERN_PLATFORM_PS4_SYSTEM_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_SYSTEM_HPP__

#include <cstdint>

namespace ultramodern::platform::ps4::detail {
    int32_t initialize_user_service();
    int32_t get_initial_user(int32_t* user_id);
    void terminate_user_service();
    void shutdown_audio_service();
    void shutdown_input_service();
}

#endif
