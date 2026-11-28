#ifndef __ULTRAMODERN_PLATFORM_PS4_FILESYSTEM_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_FILESYSTEM_HPP__

#include <filesystem>

namespace ultramodern::platform::ps4 {
    const std::filesystem::path& resource_root();
    std::filesystem::path resolve_resource_path(const std::filesystem::path& relative_path);
}

#endif
