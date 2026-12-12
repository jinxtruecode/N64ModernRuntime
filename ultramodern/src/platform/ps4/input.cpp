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
#include "ultramodern/ultra_trace.hpp" // recomp_runtime_get_rdram(): guest RDRAM

// Forward declarations: these are defined in ps4_game/ps4_osd_input.cpp (built
// into ps4_game). ultramodern cannot include ps4_game headers directly.
namespace pokestadium {
void ps4_osd_process_input(const ultramodern::platform::ps4::PadInputState& state,
                           int source_player, uint64_t now_ms);
bool ps4_osd_captures_game_input();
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

ultramodern::platform::ps4::PadInputState read_pad_input(
    const OrbisPadData& data) {
    using ultramodern::platform::ps4::PadSource;

    const uint32_t buttons = data.buttons;
    uint64_t sources = 0;
    auto set = [&sources](PadSource source) {
        sources |= (1ull << static_cast<uint8_t>(source));
    };

    if (buttons & ORBIS_PAD_BUTTON_CROSS)    set(PadSource::Cross);
    if (buttons & ORBIS_PAD_BUTTON_CIRCLE)   set(PadSource::Circle);
    if (buttons & ORBIS_PAD_BUTTON_SQUARE)   set(PadSource::Square);
    if (buttons & ORBIS_PAD_BUTTON_TRIANGLE) set(PadSource::Triangle);
    if (buttons & ORBIS_PAD_BUTTON_L1)       set(PadSource::L1);
    if (buttons & ORBIS_PAD_BUTTON_R1)       set(PadSource::R1);
    if (buttons & ORBIS_PAD_BUTTON_L2)       set(PadSource::L2);
    if (buttons & ORBIS_PAD_BUTTON_R2)       set(PadSource::R2);
    if (buttons & ORBIS_PAD_BUTTON_L3)       set(PadSource::L3);
    if (buttons & ORBIS_PAD_BUTTON_R3)       set(PadSource::R3);
    if (buttons & ORBIS_PAD_BUTTON_OPTIONS)  set(PadSource::Options);
    if (buttons & ORBIS_PAD_BUTTON_TOUCH_PAD) set(PadSource::Touchpad);
    if (buttons & ORBIS_PAD_BUTTON_UP)       set(PadSource::DpadUp);
    if (buttons & ORBIS_PAD_BUTTON_DOWN)     set(PadSource::DpadDown);
    if (buttons & ORBIS_PAD_BUTTON_LEFT)     set(PadSource::DpadLeft);
    if (buttons & ORBIS_PAD_BUTTON_RIGHT)    set(PadSource::DpadRight);

    // Triggers: an analog pull past half range counts as the button, matching
    // the historical Z-on-L2/R2 behaviour.
    if (ultramodern::platform::ps4::analog_trigger_pressed(data.analogButtons.l2)) set(PadSource::L2);
    if (ultramodern::platform::ps4::analog_trigger_pressed(data.analogButtons.r2)) set(PadSource::R2);

    // Right stick -> digital C-button sources (the historical default map).
    ultramodern::platform::ps4::PadInputState state{
        .sources = sources,
        .left_x = data.leftStick.x,
        .left_y = data.leftStick.y,
    };
    ultramodern::platform::ps4::add_right_stick_directions(
        state, data.rightStick.x, data.rightStick.y);
    return state;
}

// Pokémon Stadium captura a presença dos controles UMA vez, no boot
// (Cont_SetupControllers -> osContInit -> Cont_InitControllers grava contId por
// porta), e Cont_ReadInputs descarta qualquer porta com contId == 0. Um pad
// ligado depois disso nunca recebia um contId e sua entrada era ignorada
// ("P2 só funciona se o controle já estiver ligado antes do jogo").
//
// Aqui reconciliamos a tabela do jogo com os pads vivos a cada frame: quando um
// pad acabou de conectar, anexamos a porta exatamente como Cont_InitControllers
// faria (contId = porta+1, statusData/controllerData e o bit em
// gControllerBits). Portas sem pad continuam com contId == 0, então o jogo NÃO
// oferece 2P/3P/4P sem um controle presente. Endereços fixos do ROM US:
//   gControllers       0x800A7320 (Controller[4], 0x24 cada)
//   gControllerBits    0x800A73C8
//   gControllerStatuses 0x800A73D0 (OSContStatus[4], 4 bytes cada)
//   gControllerPads    0x800A73E0 (OSContPad[4], 6 bytes cada)
// RDRAM é armazenada em words little-endian: bytes em (addr ^ 3), halfwords em
// (addr ^ 2); words alinhadas direto em addr.
void sync_guest_controller_table_locked() {
    uint8_t* ram = recomp_runtime_get_rdram();
    if (ram == nullptr) {
        return;
    }

    constexpr uint32_t kControllers = 0x000A7320u;
    constexpr uint32_t kBits        = 0x000A73C8u;
    constexpr uint32_t kStatuses    = 0x800A73D0u;
    constexpr uint32_t kPads        = 0x800A73E0u;

    const uint8_t bits = ram[kBits ^ 3u];
    uint8_t new_bits = bits;
    for (int port = 0; port < kControllerCount; ++port) {
        if (!pad_state.slots[port].connected) {
            continue;
        }
        const uint32_t base = kControllers + static_cast<uint32_t>(port) * 0x24u;
        const int16_t cont_id = *reinterpret_cast<const int16_t*>(ram + (base ^ 2u));
        if (cont_id != 0) {
            continue; // already attached (kept across disconnect, like real HW)
        }
        *reinterpret_cast<int16_t*>(ram + (base ^ 2u)) =
            static_cast<int16_t>(port + 1);
        *reinterpret_cast<uint32_t*>(ram + base + 0x1Cu) = kStatuses + port * 4u;
        *reinterpret_cast<uint32_t*>(ram + base + 0x20u) = kPads + port * 6u;
        new_bits = static_cast<uint8_t>(new_bits | (1u << port));
    }
    if (new_bits != bits) {
        ram[kBits ^ 3u] = new_bits;
        psr_trace_now("[pad] guest controller table updated: bits=0x%02X (hot-plug)",
                      static_cast<unsigned>(new_bits));
    }
}

void poll_input() {
    std::lock_guard lock{pad_state.mutex};
    refresh_pads_locked();
    sync_guest_controller_table_locked();

    // Overlay/menu L3+R3: ANY player's pad must be able to open it. Before, only
    // the first connected pad was fed to the OSD, so P2/P3/P4 pressing L3+R3 did
    // nothing. Merge every connected pad into one input frame: sources are
    // OR'ed (so the L3+R3 combo counts from any pad) and the left stick comes
    // from the pad with the largest deflection (so any player can navigate).
    ultramodern::platform::ps4::PadInputState merged{};
    bool any_connected = false;
    int combo_player = -1;
    float best_mag2 = 0.0f;
    for (int i = 0; i < kControllerCount; ++i) {
        if (!pad_state.slots[i].connected) {
            continue;
        }
        const auto state = read_pad_input(pad_state.slots[i].data);
        merged.sources |= state.sources;
        const float mag2 = state.left_x * state.left_x + state.left_y * state.left_y;
        if (!any_connected || mag2 > best_mag2) {
            merged.left_x = state.left_x;
            merged.left_y = state.left_y;
            best_mag2 = mag2;
        }
        // Guarda QUAL jogador apertou L3+R3: o menu de INPUT abre no perfil
        // desse jogador (cada jogador tem o seu mapa próprio).
        const bool combo_on =
            (state.sources & (1ull << static_cast<uint8_t>(
                ultramodern::platform::ps4::PadSource::L3))) != 0 &&
            (state.sources & (1ull << static_cast<uint8_t>(
                ultramodern::platform::ps4::PadSource::R3))) != 0;
        if (combo_on && combo_player < 0) {
            combo_player = i;
        }
        any_connected = true;
    }
    if (any_connected) {
        const uint64_t now_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        pokestadium::ps4_osd_process_input(merged, combo_player, now_ms);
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
        read_pad_input(slot.data), controller_num);
    *buttons = mapped.buttons;
    *x = mapped.stick_x;
    *y = mapped.stick_y;

    // While the OSD menu is open it owns the pad: report a connected but idle
    // controller so the game does not act on menu navigation presses.
    if (pokestadium::ps4_osd_captures_game_input()) {
        *buttons = 0;
        *x = 0.0f;
        *y = 0.0f;
    }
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

    // Presença REAL da porta (o pad desta porta está conectado agora). O suporte
    // a controle ligado depois do boot é feito por sync_guest_controller_table(),
    // que anexa a porta à tabela do jogo no frame em que o pad conecta. Reportar
    // todas as 4 portas aqui fazia o jogo (Pokémon Stadium) oferecer 2P/3P/4P
    // sem nenhum segundo controle conectado.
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
