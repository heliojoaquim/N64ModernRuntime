#include "system.hpp"

#include <cstdio>
#include <mutex>

#include <orbis/UserService.h>

namespace {
std::mutex user_service_mutex;
bool user_service_ready = false;
bool user_service_owned = false;
}

int32_t ultramodern::platform::ps4::detail::initialize_user_service() {
    std::lock_guard lock{user_service_mutex};
    if (user_service_ready) {
        return 0;
    }

    const int32_t result = sceUserServiceInitialize(nullptr);
    if (result == 0) {
        user_service_ready = true;
        user_service_owned = true;
        return 0;
    }
    if (result == ORBIS_USER_SERVICE_ERROR_ALREADY_INITIALIZED) {
        user_service_ready = true;
        return 0;
    }
    return result;
}

int32_t ultramodern::platform::ps4::detail::get_initial_user(int32_t* user_id) {
    const int32_t init_result = initialize_user_service();
    if (init_result != 0) {
        return init_result;
    }
    return sceUserServiceGetInitialUser(user_id);
}

void ultramodern::platform::ps4::detail::terminate_user_service() {
    std::lock_guard lock{user_service_mutex};
    if (!user_service_owned) {
        return;
    }

    const int32_t result = sceUserServiceTerminate();
    if (result != 0) {
        fprintf(stderr, "[PS4] sceUserServiceTerminate failed: 0x%08x\n",
                static_cast<uint32_t>(result));
        return;
    }
    user_service_ready = false;
    user_service_owned = false;
}
