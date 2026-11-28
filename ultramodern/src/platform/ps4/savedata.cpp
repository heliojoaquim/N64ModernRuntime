#include "ultramodern/platform/ps4_savedata.hpp"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

#include <orbis/SaveData.h>

namespace {
std::mutex save_data_mutex;
bool save_data_initialized = false;

void initialize_save_data() {
    std::lock_guard lock{save_data_mutex};
    if (save_data_initialized) {
        return;
    }

    const int32_t result = sceSaveDataInitialize3(0);
    if (result != 0) {
        throw std::runtime_error("sceSaveDataInitialize3 failed: " + std::to_string(result));
    }
    save_data_initialized = true;
}
}

ultramodern::platform::ps4::SaveDataMount::~SaveDataMount() {
    if (!mounted_) {
        return;
    }
    const int32_t result = sceSaveDataUmount(&mount_point_);
    if (result != 0) {
        std::fprintf(stderr, "[PS4] sceSaveDataUmount failed: 0x%08x\n",
                     static_cast<uint32_t>(result));
    }
}

void ultramodern::platform::ps4::SaveDataMount::mount(
    int32_t user_id, std::string_view directory_name, uint64_t blocks) {
    if (mounted_) {
        throw std::logic_error("PS4 SaveData is already mounted by this object");
    }
    if (directory_name.empty() ||
        directory_name.size() >= ORBIS_SAVE_DATA_DIRNAME_DATA_MAXSIZE ||
        directory_name.find_first_of("/\\") != std::string_view::npos ||
        directory_name.find('\0') != std::string_view::npos ||
        directory_name == "." || directory_name == "..") {
        throw std::invalid_argument("Invalid PS4 SaveData directory name");
    }
    if (user_id < 0) {
        throw std::invalid_argument("PS4 SaveData requires a valid user ID");
    }
    if (blocks < ORBIS_SAVE_DATA_BLOCKS_MIN2 || blocks > ORBIS_SAVE_DATA_BLOCKS_MAX) {
        throw std::invalid_argument("PS4 SaveData block count is outside the SDK limits");
    }

    initialize_save_data();

    OrbisSaveDataDirName dir_name{};
    std::memcpy(dir_name.data, directory_name.data(), directory_name.size());

    OrbisSaveDataMount2 request{};
    request.userId = user_id;
    request.dirName = &dir_name;
    request.blocks = blocks;
    request.mountMode = ORBIS_SAVE_DATA_MOUNT_MODE_RDWR |
                        ORBIS_SAVE_DATA_MOUNT_MODE_CREATE2;

    OrbisSaveDataMountResult result{};
    const int32_t mount_result = sceSaveDataMount2(&request, &result);
    if (mount_result < 0) {
        throw std::runtime_error("sceSaveDataMount2 failed: " + std::to_string(mount_result));
    }

    const size_t path_length = strnlen(result.mountPathName, sizeof(result.mountPathName));
    std::memcpy(mount_point_.data, result.mountPathName, sizeof(mount_point_.data));
    mount_point_.data[sizeof(mount_point_.data) - 1] = '\0';
    mounted_ = true;
    if (path_length == 0 || path_length == sizeof(result.mountPathName)) {
        unmount();
        throw std::runtime_error("sceSaveDataMount2 returned an invalid mount path");
    }

    path_ = std::filesystem::path{mount_point_.data};
}

void ultramodern::platform::ps4::SaveDataMount::unmount() {
    if (!mounted_) {
        return;
    }

    const int32_t result = sceSaveDataUmount(&mount_point_);
    if (result != 0) {
        throw std::runtime_error("sceSaveDataUmount failed: " + std::to_string(result));
    }
    mounted_ = false;
    path_.clear();
    mount_point_ = {};
}

bool ultramodern::platform::ps4::SaveDataMount::is_mounted() const noexcept {
    return mounted_;
}

const std::filesystem::path& ultramodern::platform::ps4::SaveDataMount::path() const {
    if (!mounted_) {
        throw std::logic_error("PS4 SaveData path requested before mounting");
    }
    return path_;
}
