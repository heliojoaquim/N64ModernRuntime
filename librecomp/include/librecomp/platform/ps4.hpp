#ifndef __LIBRECOMP_PLATFORM_PS4_HPP__
#define __LIBRECOMP_PLATFORM_PS4_HPP__

#include <cstdint>
#include <string_view>

namespace recomp {
    void initialize_ps4_storage(
        int32_t user_id, std::string_view directory_name, uint64_t blocks);
    void shutdown_ps4_storage();
}

#endif
