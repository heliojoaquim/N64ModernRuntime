#ifndef __ULTRAMODERN_PLATFORM_PS4_SAVEDATA_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_SAVEDATA_HPP__

#include <cstdint>
#include <filesystem>
#include <string_view>

#include <orbis/_types/save_data.h>

namespace ultramodern::platform::ps4 {
    class SaveDataMount {
    public:
        SaveDataMount() = default;
        ~SaveDataMount();

        SaveDataMount(const SaveDataMount&) = delete;
        SaveDataMount& operator=(const SaveDataMount&) = delete;

        void mount(int32_t user_id, std::string_view directory_name, uint64_t blocks);
        void unmount();
        bool is_mounted() const noexcept;
        const std::filesystem::path& path() const;

    private:
        OrbisSaveDataMountPoint mount_point_{};
        std::filesystem::path path_;
        bool mounted_ = false;
    };
}

#endif
