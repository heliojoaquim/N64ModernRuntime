#include "ultramodern/platform/ps4.hpp"

#include <array>
#include <cstdio>
#include <mutex>

#include <orbis/Pad.h>
#include <orbis/UserService.h>

#include "input_mapping.hpp"
#include "system.hpp"
#include "ultramodern/ps4_trace.hpp"   // psr_trace_now: no-op off-target

namespace {
constexpr int kControllerCount = 4;
constexpr int32_t kNoPadHandle = -1;

// Instrumentation (run #15: the game reports "controller not connected" and every
// step of this path failed silently or through stderr only). All latches are
// constant-initialized: no guard variables.
int pad_trace_user_logged = 0;
int pad_trace_init_logged = 0;
int pad_trace_open_done[kControllerCount] = {0};
int pad_trace_read_done[kControllerCount] = {0};
int pad_trace_conn_done[kControllerCount] = {0};
int pad_trace_disc_done[kControllerCount] = {0};

struct PadSlot {
    int32_t handle = kNoPadHandle;
    OrbisPadData data{};
    bool connected = false;
};

struct PadState {
    std::mutex mutex;
    std::array<PadSlot, kControllerCount> slots{};
    int32_t user_id = ORBIS_USER_SERVICE_USER_ID_INVALID;
    bool pad_initialized = false;
    int32_t last_init_error = 0;
};

PadState pad_state;

void log_error_once(const char* operation, int32_t result) {
    if (result == pad_state.last_init_error) {
        return;
    }
    pad_state.last_init_error = result;
    std::fprintf(stderr, "[PS4] %s failed: 0x%08x\n",
                 operation, static_cast<uint32_t>(result));
}

bool initialize_pad_locked() {
    if (pad_state.pad_initialized) {
        return true;
    }

    int32_t result = ultramodern::platform::ps4::detail::get_initial_user(&pad_state.user_id);
    if (__atomic_exchange_n(&pad_trace_user_logged, 1, __ATOMIC_RELAXED) == 0) {
        psr_trace_now("[pad] get_initial_user rc=0x%08X user_id=0x%08X",
                      (unsigned)result, (unsigned)pad_state.user_id);
    }
    if (result != 0) {
        log_error_once("sceUserServiceGetInitialUser", result);
        return false;
    }
    if (pad_state.user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) {
        // Used to be a silent dead end: the pad can never open without a user.
        psr_trace_now("[pad] get_initial_user returned INVALID user_id (0x%08X) - "
                      "scePadOpen cannot work", (unsigned)pad_state.user_id);
        return false;
    }

    result = scePadInit();
    if (__atomic_exchange_n(&pad_trace_init_logged, 1, __ATOMIC_RELAXED) == 0) {
        psr_trace_now("[pad] scePadInit rc=0x%08X", (unsigned)result);
    }
    if (result != 0) {
        log_error_once("scePadInit", result);
        return false;
    }

    pad_state.pad_initialized = true;
    pad_state.last_init_error = 0;
    return true;
}

void close_pad_locked(PadSlot& slot) {
    if (slot.handle != kNoPadHandle) {
        const int32_t result = scePadClose(slot.handle);
        if (result != 0) {
            std::fprintf(stderr, "[PS4] scePadClose failed: 0x%08x\n",
                         static_cast<uint32_t>(result));
        }
    }
    slot.handle = kNoPadHandle;
    slot.connected = false;
    slot.data = {};
}

void refresh_pads_locked() {
    if (!initialize_pad_locked()) {
        return;
    }

    for (int index = 0; index < kControllerCount; ++index) {
        PadSlot& slot = pad_state.slots[index];
        if (slot.handle == kNoPadHandle) {
            slot.handle = scePadOpen(
                pad_state.user_id, ORBIS_PAD_PORT_TYPE_STANDARD, index, nullptr);
            if (__atomic_exchange_n(&pad_trace_open_done[index], 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[pad] scePadOpen slot=%d user=0x%08X rc=0x%08X",
                              index, (unsigned)pad_state.user_id, (unsigned)slot.handle);
            }
            if (slot.handle < 0) {
                slot.connected = false;
                continue;
            }
        }

        OrbisPadData data{};
        const int32_t result = scePadRead(slot.handle, &data, 1);
        if (__atomic_exchange_n(&pad_trace_read_done[index], 1, __ATOMIC_RELAXED) == 0) {
            psr_trace_now("[pad] scePadRead slot=%d rc=%d connected=%d buttons=0x%08X",
                          index, (int)result, (int)data.connected, (unsigned)data.buttons);
        }
        // CONVENTION, measured on hardware in run #16: scePadRead returns the number
        // of NEW EVENTS since the last poll, not a status. A DS4 sitting still
        // returns 0 (and `data` is left zeroed), which the previous code read as
        // "pad gone": it closed the handle and reopened it on every poll, and the
        // guest saw CONT_NO_RESPONSE -> "Controller 1 is not connected".
        //   rc < 0                 -> real error                -> close
        //   rc == 0                -> no new event: KEEP the slot as it is (the
        //                             previous sample in slot.data is still valid)
        //   rc > 0, connected == 0 -> explicit disconnect       -> close
        //   rc > 0, connected != 0 -> refresh the sample
        if (result < 0) {
            if (slot.connected &&
                __atomic_exchange_n(&pad_trace_disc_done[index], 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[pad] slot=%d DISCONNECTED (rc=%d error)", index, (int)result);
            }
            close_pad_locked(slot);
            continue;
        }
        if (result == 0) {
            continue;  // no event: leave connected/data untouched
        }
        if (data.connected == 0) {
            if (slot.connected &&
                __atomic_exchange_n(&pad_trace_disc_done[index], 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[pad] slot=%d DISCONNECTED (rc=%d connected=0)", index, (int)result);
            }
            close_pad_locked(slot);
            continue;
        }

        if (!slot.connected &&
            __atomic_exchange_n(&pad_trace_conn_done[index], 1, __ATOMIC_RELAXED) == 0) {
            psr_trace_now("[pad] slot=%d CONNECTED (rc=%d buttons=0x%08X)",
                          index, (int)result, (unsigned)data.buttons);
        }
        slot.data = data;
        slot.connected = true;
    }
}

ultramodern::platform::ps4::detail::PadInputState read_pad_input(
    const OrbisPadData& data) {
    const uint32_t buttons = data.buttons;
    return {
        .cross = (buttons & ORBIS_PAD_BUTTON_CROSS) != 0,
        .circle = (buttons & ORBIS_PAD_BUTTON_CIRCLE) != 0,
        .options = (buttons & ORBIS_PAD_BUTTON_OPTIONS) != 0,
        .up = (buttons & ORBIS_PAD_BUTTON_UP) != 0,
        .down = (buttons & ORBIS_PAD_BUTTON_DOWN) != 0,
        .left = (buttons & ORBIS_PAD_BUTTON_LEFT) != 0,
        .right = (buttons & ORBIS_PAD_BUTTON_RIGHT) != 0,
        .l1 = (buttons & ORBIS_PAD_BUTTON_L1) != 0,
        .r1 = (buttons & ORBIS_PAD_BUTTON_R1) != 0,
        .l2 = (buttons & ORBIS_PAD_BUTTON_L2) != 0,
        .r2 = (buttons & ORBIS_PAD_BUTTON_R2) != 0,
        .left_x = data.leftStick.x,
        .left_y = data.leftStick.y,
        .right_x = data.rightStick.x,
        .right_y = data.rightStick.y,
        .l2_pressure = data.analogButtons.l2,
        .r2_pressure = data.analogButtons.r2,
    };
}

void poll_input() {
    std::lock_guard lock{pad_state.mutex};
    refresh_pads_locked();
}

bool get_input(int controller_num, uint16_t* buttons, float* x, float* y) {
    if (controller_num < 0 || controller_num >= kControllerCount ||
        buttons == nullptr || x == nullptr || y == nullptr) {
        return false;
    }

    std::lock_guard lock{pad_state.mutex};
    PadSlot& slot = pad_state.slots[controller_num];
    if (!slot.connected) {
        refresh_pads_locked();
    }
    if (!slot.connected) {
        return false;
    }

    const auto mapped = ultramodern::platform::ps4::detail::map_pad_input(
        read_pad_input(slot.data));
    *buttons = mapped.buttons;
    *x = mapped.stick_x;
    *y = mapped.stick_y;
    return true;
}

void set_rumble(int controller_num, bool rumble) {
    if (controller_num < 0 || controller_num >= kControllerCount) {
        return;
    }

    std::lock_guard lock{pad_state.mutex};
    PadSlot& slot = pad_state.slots[controller_num];
    if (!slot.connected || slot.handle == kNoPadHandle) {
        return;
    }

    const OrbisPadVibeParam vibration{
        .lgMotor = static_cast<uint8_t>(rumble ? 0xFF : 0),
        .smMotor = static_cast<uint8_t>(rumble ? 0xFF : 0),
    };
    const int32_t result = scePadSetVibration(slot.handle, &vibration);
    if (result != 0) {
        std::fprintf(stderr, "[PS4] scePadSetVibration failed: 0x%08x\n",
                     static_cast<uint32_t>(result));
    }
}

ultramodern::input::connected_device_info_t get_connected_device_info(int controller_num) {
    if (controller_num < 0 || controller_num >= kControllerCount) {
        return {};
    }

    std::lock_guard lock{pad_state.mutex};
    PadSlot& slot = pad_state.slots[controller_num];
    if (!slot.connected) {
        refresh_pads_locked();
    }

    return {
        .connected_device = slot.connected
            ? ultramodern::input::Device::Controller
            : ultramodern::input::Device::None,
        .connected_pak = ultramodern::input::Pak::None,
    };
}

void shutdown_input() {
    std::lock_guard lock{pad_state.mutex};
    for (PadSlot& slot : pad_state.slots) {
        close_pad_locked(slot);
    }
}
}

ultramodern::input::callbacks_t ultramodern::platform::ps4::input_callbacks() {
    return {
        .poll_input = poll_input,
        .get_input = get_input,
        .set_rumble = set_rumble,
        .get_connected_device_info = get_connected_device_info,
    };
}

namespace ultramodern::platform::ps4 {
void detail::shutdown_input_service() {
    shutdown_input();
}
}
