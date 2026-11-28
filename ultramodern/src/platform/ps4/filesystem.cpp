#include "ultramodern/platform/ps4_filesystem.hpp"

#include <stdexcept>

const std::filesystem::path& ultramodern::platform::ps4::resource_root() {
    static const std::filesystem::path root{"/app0"};
    return root;
}

std::filesystem::path ultramodern::platform::ps4::resolve_resource_path(
    const std::filesystem::path& relative_path) {
    if (relative_path.is_absolute() || relative_path.has_root_name() ||
        relative_path.has_root_directory()) {
        throw std::invalid_argument("PS4 resource paths must be relative to /app0");
    }

    for (const auto& component : relative_path) {
        if (component == "..") {
            throw std::invalid_argument("PS4 resource paths cannot escape /app0");
        }
    }
    return resource_root() / relative_path.lexically_normal();
}
