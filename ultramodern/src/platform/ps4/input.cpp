#include "ultramodern/platform/ps4.hpp"

#include <array>
#include <cstdio>
#include <mutex>
#include <chrono>

#include <orbis/Pad.h>
#include <orbis/UserService.h>

#include "input_mapping.hpp"
#include "system.hpp"
#include "ultramodern/ps4_trace.hpp"   // psr_trace_now: no-op off-target

// Forward declaration: ps4_osd_process_input is defined in ps4_game/ps4_osd_input.cpp
// (built into ps4_game). ultramodern cannot include ps4_game headers directly.
namespace pokestadium {
void ps4_osd_process_input(bool l3, bool r3, uint64_t now_ms);
}

namespace {
constexpr int kControllerCount = 4;
constexpr int32_t kNoPadHandle = -1;

// PS4 pad model (run #16): a player is ONE LOGGED-IN USER'S pad, not "port N
// of the launching user". The old code opened port 0..3 for the SAME user and
// on FW 13.50 the pad library answered port 1 with a second handle to the SAME
// physical pad (boot trace: scePadOpen slot=0 rc=0x03980500, slot=1
// rc=0x03990500, slots 2-3 = 0x809B0003 with one pad connected) - the game
// then saw P2 perfectly mirroring P1. Conker-PS4's ps4_pad.cpp defines the
// working model: scePadOpen(user, ORBIS_PAD_PORT_TYPE_STANDARD, 0, nullptr)
// once per logged-in user, from sceUserServiceGetLoginUserIdList. A second
// player joins by pressing PS on their pad and logging in, exactly like any
// other local-multiplayer PS4 title.

// Instrumentation (run #15: the game reports "controller not connected" and every
// step of this path failed silently or through stderr only). All latches are
// constant-initialized: no guard variables.
int pad_trace_user_logged = 0;
int pad_trace_users_logged = 0;
int pad_trace_init_logged = 0;
int pad_trace_open_done[kControllerCount] = {0};
int pad_trace_read_done[kControllerCount] = {0};
int pad_trace_conn_done[kControllerCount] = {0};
int pad_trace_disc_done[kControllerCount] = {0};
// Step 4: scePadClose fails with 0x80920003 on every frame for a slot the pad
// library already invalidated; stderr printed ~13 lines/s. Keep a per-slot
// counter and only print the first two plus every 256th failure.
int pad_trace_close_fail[kControllerCount] = {0};

struct PadSlot {
    int32_t handle = kNoPadHandle;
    // The user this slot's handle belongs to (invalid while closed). Two slots
    // must never hold handles for the same user: that is the ghost duplicate
    // this file used to produce (P2 mirroring P1).
    int32_t user_id = ORBIS_USER_SERVICE_USER_ID_INVALID;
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

// The players' pads, in login order: each logged-in user contributes their
// assigned pad (always port 0). Falls back to the launching user when the
// login list is unavailable/empty, so the single-player path can never regress.
// Returns how many users were written; entries are distinct by construction.
int collect_pad_users_locked(int32_t out[kControllerCount]) {
    int count = 0;
    OrbisUserServiceLoginUserIdList users{};
    if (sceUserServiceGetLoginUserIdList(&users) == 0) {
        for (int i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; ++i) {
            const int32_t user = users.userId[i];
            // -1 = empty entry, 0 = not a login user (Conker filters it too).
            if (user == ORBIS_USER_SERVICE_USER_ID_INVALID || user == 0) {
                continue;
            }
            bool duplicate = false;
            for (int j = 0; j < count; ++j) {
                if (out[j] == user) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                out[count++] = user;
            }
        }
    }
    if (count == 0 && pad_state.user_id != ORBIS_USER_SERVICE_USER_ID_INVALID &&
        pad_state.user_id != 0) {
        out[count++] = pad_state.user_id;
    }
    if (__atomic_exchange_n(&pad_trace_users_logged, 1, __ATOMIC_RELAXED) == 0) {
        psr_trace_now("[pad] login users: n=%d u0=0x%08X u1=0x%08X u2=0x%08X u3=0x%08X",
                      count,
                      count > 0 ? (unsigned)out[0] : 0u,
                      count > 1 ? (unsigned)out[1] : 0u,
                      count > 2 ? (unsigned)out[2] : 0u,
                      count > 3 ? (unsigned)out[3] : 0u);
    }
    return count;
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
            const int index = static_cast<int>(&slot - pad_state.slots.data());
            if (index >= 0 && index < kControllerCount) {
                const int n = __atomic_fetch_add(&pad_trace_close_fail[index], 1,
                                                 __ATOMIC_RELAXED);
                if (n < 2 || (n & 255) == 0) {
                    std::fprintf(stderr,
                                 "[PS4] scePadClose failed: 0x%08x (slot=%d count=%d)\n",
                                 static_cast<uint32_t>(result), index, n + 1);
                }
            }
        }
    }
    slot.handle = kNoPadHandle;
    slot.user_id = ORBIS_USER_SERVICE_USER_ID_INVALID;
    slot.connected = false;
    slot.data = {};
}

void refresh_pads_locked() {
    if (!initialize_pad_locked()) {
        return;
    }

    // One login-list walk per refresh (a syscall), only while some slot is
    // still closed: it is what picks up a second pad the moment its user
    // presses PS and logs in.
    int32_t users[kControllerCount] = {
        ORBIS_USER_SERVICE_USER_ID_INVALID, ORBIS_USER_SERVICE_USER_ID_INVALID,
        ORBIS_USER_SERVICE_USER_ID_INVALID, ORBIS_USER_SERVICE_USER_ID_INVALID};
    int user_count = 0;
    for (int index = 0; index < kControllerCount; ++index) {
        if (pad_state.slots[index].handle == kNoPadHandle) {
            user_count = collect_pad_users_locked(users);
            break;
        }
    }

    for (int index = 0; index < kControllerCount; ++index) {
        PadSlot& slot = pad_state.slots[index];
        if (slot.handle == kNoPadHandle) {
            if (index >= user_count) {
                continue;
            }
            // Never open a user another live slot already holds: the pad
            // library grants a second handle for the same pad, which the game
            // saw as a ghost P2 mirroring P1.
            bool claimed = false;
            for (int j = 0; j < kControllerCount; ++j) {
                if (j != index && pad_state.slots[j].handle != kNoPadHandle &&
                    pad_state.slots[j].user_id == users[index]) {
                    claimed = true;
                    break;
                }
            }
            if (claimed) {
                continue;
            }
            slot.handle = scePadOpen(
                users[index], ORBIS_PAD_PORT_TYPE_STANDARD, 0, nullptr);
            if (__atomic_exchange_n(&pad_trace_open_done[index], 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[pad] scePadOpen slot=%d user=0x%08X port=0 rc=0x%08X",
                              index, (unsigned)users[index], (unsigned)slot.handle);
            }
            if (slot.handle < 0) {
                slot.connected = false;
                continue;
            }
            slot.user_id = users[index];
        }

        OrbisPadData data{};
        // scePadReadState returns the CURRENT state: `connected` is meaningful on
        // the very first call, with no event required. scePadRead (the previous
        // call) only reports NEW EVENTS, so a pad sitting still returned 0 and the
        // slot stayed "not connected" until the player moved — and the guest's
        // osContInit, answered before any event exists, saw no controller at all.
        // This is the same call the Conker-PS4 port uses.
        const int32_t result = scePadReadState(slot.handle, &data);
        if (__atomic_exchange_n(&pad_trace_read_done[index], 1, __ATOMIC_RELAXED) == 0) {
            psr_trace_now("[pad] scePadReadState slot=%d rc=%d connected=%d buttons=0x%08X",
                          index, (int)result, (int)data.connected, (unsigned)data.buttons);
        }
        if (result < 0) {
            if (slot.connected &&
                __atomic_exchange_n(&pad_trace_disc_done[index], 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[pad] slot=%d DISCONNECTED (rc=%d error)", index, (int)result);
            }
            close_pad_locked(slot);
            continue;
        }

        const bool was_connected = slot.connected;
        slot.data = data;
        slot.connected = (data.connected != 0);
        if (!slot.connected) {
            // Present but not connected: keep the handle (never churn it) and only
            // report the transition.
            if (was_connected &&
                __atomic_exchange_n(&pad_trace_disc_done[index], 1, __ATOMIC_RELAXED) == 0) {
                psr_trace_now("[pad] slot=%d DISCONNECTED (state connected=0)", index);
            }
            continue;
        }
        if (!was_connected &&
            __atomic_exchange_n(&pad_trace_conn_done[index], 1, __ATOMIC_RELAXED) == 0) {
            psr_trace_now("[pad] slot=%d CONNECTED (rc=%d buttons=0x%08X)",
                          index, (int)result, (unsigned)data.buttons);
        }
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
        .l3 = (buttons & ORBIS_PAD_BUTTON_L3) != 0,
        .r3 = (buttons & ORBIS_PAD_BUTTON_R3) != 0,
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

    // Overlay L3+R3: detecta pressão simultânea nos sticks do primeiro pad
    // conectado e alterna a visibilidade do overlay.
    for (int i = 0; i < kControllerCount; ++i) {
        if (pad_state.slots[i].connected) {
            const auto& data = pad_state.slots[i].data;
            const uint64_t now_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            pokestadium::ps4_osd_process_input(
                (data.buttons & ORBIS_PAD_BUTTON_L3) != 0,
                (data.buttons & ORBIS_PAD_BUTTON_R3) != 0,
                now_ms);
            break;
        }
    }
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
