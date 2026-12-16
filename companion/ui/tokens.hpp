// Cheeky Companion's look in one place: colors, type styles and sizes.
// The structure of the type styles is adapted from Sim-QVFR,
// src/launcher/ui/theme_tokens.h, Copyright (c) 2026 Williem3
// (https://github.com/Williem3/Sim-QVFR). See Sim-QVFR-LICENSE.md and
// ../THIRD-PARTY.txt. The palette is Cheeky's own.
#pragma once
#include <cstdint>

namespace cheeky::companion::ui::tokens {
// Colors, 0xRRGGBB: warm aubergine surfaces, a coral accent, and one hue per section.
inline constexpr std::uint32_t
    background = 0x18131D, rail = 0x110D15, surface = 0x231C2A, raised = 0x30273A, raised_hover = 0x3C3148,
    line = 0x3A3046, border = 0x75677F, text = 0xF7F1F8, muted = 0xB9ACC2, disabled = 0x75687F,
    accent = 0xFF7D5C, accent_hover = 0xFF9579, on_accent = 0x1C0F14,
    live = 0x62D9B5, live_surface = 0x1C3833, warning = 0xFFC76E, warning_surface = 0x3D2F1C, danger = 0xFF7C8A,
    switch_off = 0x5A4D66, knob = 0xFFFFFF,
    upscaling = 0xFF7D5C, frame_gen = 0x62D9B5, dlss5 = 0xB79BFF, headset = 0xFFC76E;

enum class Family : std::uint8_t { inter, jost };
struct FamilyInfo {
    const wchar_t* name;     // In the bundled font files.
    const wchar_t* fallback; // Installed family when they cannot be loaded.
};
inline constexpr FamilyInfo families[] = {{L"Inter", L"Segoe UI"}, {L"Jost*", L"Segoe UI"}};

// Size and line height in DIPs, weight, family, equal-width digits, capitals, letter spacing in em.
struct TypeStyle {
    float size, line_height;
    int weight;
    Family family = Family::inter;
    bool tabular = false, upper = false;
    float tracking = 0;
};
inline constexpr TypeStyle
    brand{27, 30, 900, Family::jost}, hero{31, 32, 900, Family::jost, false, true}, hero_small{22, 25, 900, Family::jost, false, true},
    title{30, 36, 900, Family::jost}, heading{17, 22, 700, Family::jost},
    tab{13, 18, 800, Family::jost, false, true, .08F}, section{13, 18, 800, Family::jost, false, true, .1F},
    launch{15, 20, 800, Family::jost, false, true, .06F}, rail_code{23, 25, 900, Family::jost}, rail_name{11, 14, 500},
    number{32, 36, 900, Family::jost, true},
    body{14, 20, 400}, strong{14, 20, 600}, detail{12.5F, 17, 400}, value{13, 18, 600, Family::inter, true}, badge{12, 16, 600};

inline constexpr float radius = 6, control_radius = 5, control_height = 34, rail_width = 134, topbar_height = 66,
    switch_width = 44, switch_height = 24;
}
