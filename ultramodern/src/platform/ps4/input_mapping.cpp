#include "input_mapping.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace {
constexpr int32_t kStickDeadzone = 8000;

constexpr uint16_t kN64A = 0x8000;
constexpr uint16_t kN64B = 0x4000;
constexpr uint16_t kN64Z = 0x2000;
constexpr uint16_t kN64Start = 0x1000;
constexpr uint16_t kN64Up = 0x0800;
constexpr uint16_t kN64Down = 0x0400;
constexpr uint16_t kN64Left = 0x0200;
constexpr uint16_t kN64Right = 0x0100;
constexpr uint16_t kN64L = 0x0020;
constexpr uint16_t kN64R = 0x0010;
constexpr uint16_t kN64CUp = 0x0008;
constexpr uint16_t kN64CDown = 0x0004;
constexpr uint16_t kN64CLeft = 0x0002;
constexpr uint16_t kN64CRight = 0x0001;

using ultramodern::platform::ps4::PadBinding;
using ultramodern::platform::ps4::PadN64Button;
using ultramodern::platform::ps4::PadSource;

constexpr int kN64ButtonCount = static_cast<int>(PadN64Button::Count);
constexpr int kSlotCount = ultramodern::platform::ps4::kPadBindingSlots;

const uint16_t kN64Bits[kN64ButtonCount] = {
    kN64A, kN64B, kN64Z, kN64Start, kN64L, kN64R,
    kN64CUp, kN64CDown, kN64CLeft, kN64CRight,
    kN64Up, kN64Down, kN64Left, kN64Right,
};

struct DefaultBinding {
    PadSource slot0;
    PadSource slot1;
};

// Exactly the historical hardcoded map this port shipped with, so a fresh
// install with no psr_osd.cfg behaves byte-for-byte like before rebinding
// existed.
const DefaultBinding kDefaults[kN64ButtonCount] = {
    /* A        */ {PadSource::Cross,  PadSource::None},
    /* B        */ {PadSource::Circle, PadSource::None},
    /* Z        */ {PadSource::L2,     PadSource::R2},
    /* Start    */ {PadSource::Options, PadSource::None},
    /* L        */ {PadSource::L1,     PadSource::None},
    /* R        */ {PadSource::R1,     PadSource::None},
    /* C-Up     */ {PadSource::RStickUp, PadSource::None},
    /* C-Down   */ {PadSource::RStickDown, PadSource::None},
    /* C-Left   */ {PadSource::RStickLeft, PadSource::None},
    /* C-Right  */ {PadSource::RStickRight, PadSource::None},
    /* D-Up     */ {PadSource::DpadUp, PadSource::None},
    /* D-Down   */ {PadSource::DpadDown, PadSource::None},
    /* D-Left   */ {PadSource::DpadLeft, PadSource::None},
    /* D-Right  */ {PadSource::DpadRight, PadSource::None},
};

// Two slots per N64 button; the menu only edits slot 0 and clears slot 1.
// One independent table per player (porta de controle).
constexpr int kPlayerCount = ultramodern::platform::ps4::kPadPlayerCount;
PadBinding g_bindings[kPlayerCount][kN64ButtonCount][kSlotCount];

bool g_defaults_installed = false;

int clamp_player(int player) {
    return (player >= 0 && player < kPlayerCount) ? player : 0;
}

uint64_t source_bit(PadSource source) {
    return 1ull << static_cast<uint8_t>(source);
}

void install_defaults_locked(int player) {
    for (int b = 0; b < kN64ButtonCount; ++b) {
        g_bindings[player][b][0].source = static_cast<uint8_t>(kDefaults[b].slot0);
        g_bindings[player][b][1].source = static_cast<uint8_t>(kDefaults[b].slot1);
    }
}

void install_all_defaults_locked() {
    for (int p = 0; p < kPlayerCount; ++p) {
        install_defaults_locked(p);
    }
    g_defaults_installed = true;
}

void ensure_defaults() {
    if (!g_defaults_installed) {
        install_all_defaults_locked();
    }
}

int32_t axis_value(uint8_t value) {
    return (static_cast<int32_t>(value) - 128) * 256;
}

// One physical stick -> unit vector whose length is the normalized deflection.
//
// The Orbis pad reports each axis as a byte around 128. The radial deadzone
// removes the rest wobble and the remaining travel is rescaled linearly to
// [0, 1], so a half tilt is half speed instead of a full press. Y is negated to
// match the N64 convention (positive = up).
struct StickVector {
    float x;
    float y;
};

StickVector read_stick(uint8_t raw_x, uint8_t raw_y) {
    const int32_t x = axis_value(raw_x);
    const int32_t y = axis_value(raw_y);
    const float magnitude = std::hypot(
        static_cast<float>(x), static_cast<float>(y));
    if (magnitude <= static_cast<float>(kStickDeadzone)) {
        return {0.0f, 0.0f};
    }
    const float output_magnitude = std::min(
        (magnitude - static_cast<float>(kStickDeadzone)) /
            (32767.0f - static_cast<float>(kStickDeadzone)),
        1.0f);
    return {
        (static_cast<float>(x) / magnitude) * output_magnitude,
        (-static_cast<float>(y) / magnitude) * output_magnitude,
    };
}

struct SourceInfo {
    PadSource source;
    const char* key;
    const char* label;
};

const SourceInfo kSources[] = {
    {PadSource::None,        "NONE",       "NONE"},
    {PadSource::Cross,       "CROSS",      "CROSS"},
    {PadSource::Circle,      "CIRCLE",     "CIRCLE"},
    {PadSource::Square,      "SQUARE",     "SQUARE"},
    {PadSource::Triangle,    "TRIANGLE",   "TRIANGLE"},
    {PadSource::L1,          "L1",         "L1"},
    {PadSource::R1,          "R1",         "R1"},
    {PadSource::L2,          "L2",         "L2"},
    {PadSource::R2,          "R2",         "R2"},
    {PadSource::L3,          "L3",         "L3"},
    {PadSource::R3,          "R3",         "R3"},
    {PadSource::Options,     "OPTIONS",    "OPTIONS"},
    {PadSource::Touchpad,    "TOUCHPAD",   "TOUCHPAD"},
    {PadSource::DpadUp,      "DPAD_UP",    "D-PAD UP"},
    {PadSource::DpadDown,    "DPAD_DOWN",  "D-PAD DOWN"},
    {PadSource::DpadLeft,    "DPAD_LEFT",  "D-PAD LEFT"},
    {PadSource::DpadRight,   "DPAD_RIGHT", "D-PAD RIGHT"},
    {PadSource::RStickUp,    "RSTICK_UP",  "R-STICK UP"},
    {PadSource::RStickDown,  "RSTICK_DOWN","R-STICK DOWN"},
    {PadSource::RStickLeft,  "RSTICK_LEFT","R-STICK LEFT"},
    {PadSource::RStickRight, "RSTICK_RIGHT","R-STICK RIGHT"},
};

const char* kButtonKeys[kN64ButtonCount] = {
    "A", "B", "Z", "START", "L", "R",
    "C_UP", "C_DOWN", "C_LEFT", "C_RIGHT",
    "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT",
};
const char* kButtonLabels[kN64ButtonCount] = {
    "A", "B", "Z", "START", "L", "R",
    "C-UP", "C-DOWN", "C-LEFT", "C-RIGHT",
    "D-UP", "D-DOWN", "D-LEFT", "D-RIGHT",
};
}

namespace ultramodern::platform::ps4 {
PadBinding get_pad_binding(int player, PadN64Button button, int slot) {
    ensure_defaults();
    const int b = static_cast<int>(button);
    if (b < 0 || b >= kN64ButtonCount || slot < 0 || slot >= kSlotCount) {
        return {};
    }
    return g_bindings[clamp_player(player)][b][slot];
}

void set_pad_binding(int player, PadN64Button button, int slot, PadBinding binding) {
    ensure_defaults();
    const int b = static_cast<int>(button);
    if (b < 0 || b >= kN64ButtonCount || slot < 0 || slot >= kSlotCount) {
        return;
    }
    if (static_cast<uint8_t>(binding.source) >= static_cast<uint8_t>(PadSource::Count)) {
        binding.source = static_cast<uint8_t>(PadSource::None);
    }
    g_bindings[clamp_player(player)][b][slot] = binding;
}

void reset_pad_bindings() {
    install_all_defaults_locked();
}

void reset_pad_bindings_for(int player) {
    ensure_defaults();
    if (player < 0) {
        install_all_defaults_locked();
        return;
    }
    install_defaults_locked(clamp_player(player));
}

const char* pad_source_key(PadSource source) {
    for (const SourceInfo& info : kSources) {
        if (info.source == source) {
            return info.key;
        }
    }
    return "NONE";
}

const char* pad_source_label(PadSource source) {
    for (const SourceInfo& info : kSources) {
        if (info.source == source) {
            return info.label;
        }
    }
    return "NONE";
}

bool pad_source_from_key(const char* key, PadSource* out) {
    if (key == nullptr || out == nullptr) {
        return false;
    }
    // Case-insensitive so hand-edited cfg files ("L2", "l2", "RStick_Up") work.
    const auto equals_ci = [](const char* a, const char* b) {
        while (*a != '\0' && *b != '\0') {
            if (std::toupper(static_cast<unsigned char>(*a)) !=
                std::toupper(static_cast<unsigned char>(*b))) {
                return false;
            }
            ++a;
            ++b;
        }
        return *a == '\0' && *b == '\0';
    };
    for (const SourceInfo& info : kSources) {
        if (equals_ci(info.key, key)) {
            *out = info.source;
            return true;
        }
    }
    return false;
}

void add_right_stick_directions(PadInputState& state,
                                uint8_t right_x, uint8_t right_y) {
    const int32_t x = axis_value(right_x);
    const int32_t y = axis_value(right_y);
    if (y < -kStickDeadzone) state.sources |= source_bit(PadSource::RStickUp);
    if (y >  kStickDeadzone) state.sources |= source_bit(PadSource::RStickDown);
    if (x < -kStickDeadzone) state.sources |= source_bit(PadSource::RStickLeft);
    if (x >  kStickDeadzone) state.sources |= source_bit(PadSource::RStickRight);
}

bool analog_trigger_pressed(uint8_t pressure) {
    return pressure >= 0x80;
}

const char* pad_n64_button_key(PadN64Button button) {
    const int b = static_cast<int>(button);
    return (b >= 0 && b < kN64ButtonCount) ? kButtonKeys[b] : "?";
}

const char* pad_n64_button_label(PadN64Button button) {
    const int b = static_cast<int>(button);
    return (b >= 0 && b < kN64ButtonCount) ? kButtonLabels[b] : "?";
}
}

ultramodern::platform::ps4::detail::N64InputState
ultramodern::platform::ps4::detail::map_pad_input(
    const ultramodern::platform::ps4::PadInputState& state, int player) {
    ensure_defaults();
    const int p = clamp_player(player);

    uint16_t buttons = 0;
    for (int b = 0; b < kN64ButtonCount; ++b) {
        bool active = false;
        for (int slot = 0; slot < kSlotCount; ++slot) {
            const auto source = static_cast<PadSource>(g_bindings[p][b][slot].source);
            if (source != PadSource::None && (state.sources & source_bit(source)) != 0) {
                active = true;
                break;
            }
        }
        if (active) {
            buttons |= kN64Bits[b];
        }
    }

    // Left stick -> the single N64 analog stick, with a gradient so partial
    // tilts give partial movement (minigames, cursor, movement).
    const StickVector stick = read_stick(state.left_x, state.left_y);
    return {buttons, stick.x, stick.y};
}
