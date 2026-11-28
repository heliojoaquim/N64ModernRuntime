#ifndef __LIBRECOMP_CONFIG_HPP__
#define __LIBRECOMP_CONFIG_HPP__

#include <filesystem>

namespace recomp {
    void register_config_path(std::filesystem::path path);
}

#endif
