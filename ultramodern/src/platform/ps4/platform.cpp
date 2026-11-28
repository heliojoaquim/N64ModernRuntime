#include "ultramodern/platform/ps4.hpp"

#include "system.hpp"

void ultramodern::platform::ps4::shutdown() {
    detail::shutdown_audio_service();
    detail::shutdown_input_service();
    detail::terminate_user_service();
}
