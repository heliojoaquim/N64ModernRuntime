#include "librecomp/platform/ps4.hpp"

#include <stdexcept>

#include "librecomp/config.hpp"
#include "ultramodern/platform/ps4_savedata.hpp"

namespace {
ultramodern::platform::ps4::SaveDataMount save_data_mount;
}

void recomp::initialize_ps4_storage(
    int32_t user_id, std::string_view directory_name, uint64_t blocks) {
    if (save_data_mount.is_mounted()) {
        throw std::logic_error("PS4 storage is already initialized");
    }

    save_data_mount.mount(user_id, directory_name, blocks);
    recomp::register_config_path(save_data_mount.path());
}

void recomp::shutdown_ps4_storage() {
    save_data_mount.unmount();
}
