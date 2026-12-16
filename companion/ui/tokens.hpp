// Cheeky Companion's look in one place: colors, type styles and sizes.
// The structure of the type styles is adapted from Sim-QVFR,
// src/launcher/ui/theme_tokens.h, Copyright (c) 2026 Williem3
// (https://github.com/Williem3/Sim-QVFR). See Sim-QVFR-LICENSE.md and
// ../THIRD-PARTY.txt. The palette is Cheeky's own.
#pragma once
#include <cstdint>

namespace cheeky::companion::ui::tokens {
// Colors, 0xRRGGBB: the inks of a worn screen print, from Cheeky's logo. Navy
// paper, cream text, and one ink per section. Inks with cream on them are
// deep; the light ones (cream, mustard, sage) carry text on navy.
inline constexpr std::uint32_t
    background = 0x17222A, rail = 0x10181E, surface = 0x1F2D36, raised = 0x35393C, raised_hover = 0x45494C,
    line = 0x3F464A, border = 0x8A7456, text = 0xF6DDB4, muted = 0xBFAE92, disabled = 0x8B8880,
    cream = 0xF0C181, tan = 0xDA9F5D, maroon = 0x7F221F, maroon_deep = 0x5E2019, rust = 0x7F4730, forest = 0x28392F, grey = 0x7A7C7E, charcoal = 0x3A3D40, navy = 0x17222A,
    accent = 0xDA9F5D, accent_hover = 0xEBB676, on_accent = 0x17222A,
    live = 0x9CBF8A, live_surface = 0x28392F, warning = 0xF0C181, warning_surface = 0x4A2B20, danger = 0xF09A80,
    switch_off = 0x5C5F61, knob = 0xF6DDB4,
    // Each section as light ink (marks, sliders, switches) and as a printed block with cream on it.
    upscaling = 0xE0825C, frame_gen = 0x9CBF8A, dlss5 = 0xDA9F5D, headset = 0x93B4BE,
    upscaling_block = 0x7F221F, frame_gen_block = 0x34503C, dlss5_block = 0x7F4730, headset_block = 0x2C4C5C;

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
