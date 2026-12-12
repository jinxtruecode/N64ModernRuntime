#ifndef __ULTRAMODERN_PLATFORM_PS4_HPP__
#define __ULTRAMODERN_PLATFORM_PS4_HPP__

#include <cstdint>

#include "ultramodern/input.hpp"
#include "ultramodern/ultramodern.hpp"

namespace ultramodern::platform::ps4 {
    // ── Configurable PS4 -> N64 input mapping ─────────────────────────────
    //
    // The console has no SDL and therefore no input.cfg rebinding layer like the
    // desktop host. These types are the small, self-contained equivalent: each
    // N64 digital button has up to two physical PS4 sources (two lets Z keep
    // L2+R2 as its default), and the OSD menu edits them at runtime.
    enum class PadSource : uint8_t {
        None = 0,
        Cross, Circle, Square, Triangle,
        L1, R1, L2, R2, L3, R3,
        Options, Touchpad,
        DpadUp, DpadDown, DpadLeft, DpadRight,
        RStickUp, RStickDown, RStickLeft, RStickRight,
        Count
    };

    enum class PadN64Button : uint8_t {
        A = 0, B, Z, Start, L, R,
        CUp, CDown, CLeft, CRight,
        DUp, DDown, DLeft, DRight,
        Count
    };

    struct PadBinding {
        uint8_t source = static_cast<uint8_t>(PadSource::None);
    };

    // One frame of raw sources (bit N = PadSource N active) plus the raw left
    // stick, which is the N64 analog stick and is not remappable.
    struct PadInputState {
        uint64_t sources = 0;
        uint8_t left_x = 128;
        uint8_t left_y = 128;
    };

    // Maps a raw right-stick position to the four digital RStick* sources using
    // the historical deadzone. Shared by the input poll and the host tests.
    void add_right_stick_directions(PadInputState& state,
                                    uint8_t right_x, uint8_t right_y);

    // An analog L2/R2 pull past half range counts as the digital button,
    // matching the historical Z-on-L2/R2 behaviour.
    bool analog_trigger_pressed(uint8_t pressure);

    constexpr int kPadBindingSlots = 2;

    // Uma tabela de bindings POR JOGADOR: cada jogador (porta de controle) tem
    // o seu próprio mapa PS4 -> N64. Antes havia uma única tabela global, então
    // remapear o controle do P2 mudava também o do P1.
    constexpr int kPadPlayerCount = 4;

    PadBinding get_pad_binding(int player, PadN64Button button, int slot);
    void set_pad_binding(int player, PadN64Button button, int slot, PadBinding binding);
    // Restaura os defaults de TODOS os jogadores.
    void reset_pad_bindings();
    // Restaura os defaults de um jogador só (-1 = todos).
    void reset_pad_bindings_for(int player);

    // Stable cfg key ("CROSS", "RSTICK_UP") and human label ("CROSS", "R-STICK UP").
    const char* pad_source_key(PadSource source);
    const char* pad_source_label(PadSource source);
    bool pad_source_from_key(const char* key, PadSource* out);

    const char* pad_n64_button_key(PadN64Button button);   // "A", "C_UP", ...
    const char* pad_n64_button_label(PadN64Button button); // "A", "C-UP", ...

    audio_callbacks_t audio_callbacks();
    input::callbacks_t input_callbacks();
    void shutdown();
}

#endif
