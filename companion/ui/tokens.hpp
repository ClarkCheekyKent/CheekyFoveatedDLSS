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
    cream = 0xF7CB90, tan = 0xE09F54, maroon = 0x7F221F, maroon_deep = 0x5E2019, rust = 0x7F4730, forest = 0x2A402E, grey = 0x7A7C7E, charcoal = 0x3A3D40, navy = 0x17222A,
    accent = 0xE09F54, accent_hover = 0xEBB676, on_accent = 0x17222A,
    live = 0x9CBF8A, live_surface = 0x2A402E, warning = 0xF7CB90, warning_surface = 0x4A2B20, danger = 0xF09A80,
    alert = 0xF0503C, alert_surface = 0x9E1F1A, // Only for what stops Cheeky from working.
    switch_off = 0x5C5F61, knob = 0xF6DDB4,
    donate = 0x793B36, donate_hover = 0x8A453E,
    // Each section as light ink (marks, sliders, switches) and as a printed block with cream on it.
    upscaling = 0xE0825C, frame_gen = 0x9CBF8A, dlss5 = 0xE09F54, headset = 0x93B4BE, diagnostics = 0xF7CB90,
    upscaling_block = 0x7F221F, frame_gen_block = 0x34503C, dlss5_block = 0x7F4730, headset_block = 0x2C4C5C, diagnostics_block = 0x3A3D40;

enum class Family : std::uint8_t { dm_sans, jost, alfa_slab };
struct FamilyInfo {
    const wchar_t* name;     // In the bundled font files.
    const wchar_t* fallback; // Installed family when they cannot be loaded.
};
inline constexpr FamilyInfo families[] = {{L"DM Sans", L"Segoe UI"}, {L"Jost*", L"Segoe UI"}, {L"Alfa Slab One", L"Segoe UI Black"}};

// Size and line height in DIPs, weight, family, equal-width digits, capitals, letter spacing in em.
struct TypeStyle {
    float size, line_height;
    int weight;
    Family family = Family::dm_sans;
    bool tabular = false, upper = false;
    float tracking = 0;
};
inline constexpr TypeStyle
    brand{22, 28, 400, Family::alfa_slab, false, true, .05F}, hero{29, 33, 400, Family::alfa_slab, false, true, .01F}, hero_small{21, 25, 400, Family::alfa_slab, false, true, .01F},
    title{28, 36, 400, Family::alfa_slab}, heading{17, 22, 700, Family::jost},
    tab{13, 18, 800, Family::jost, false, true, .08F}, section{13, 18, 800, Family::jost, false, true, .1F},
    launch{15, 20, 800, Family::jost, false, true, .06F}, rail_code{22, 25, 400, Family::alfa_slab}, rail_name{11, 14, 500},
    number{30, 36, 400, Family::alfa_slab, true},
    body{14, 20, 400}, strong{14, 20, 600}, detail{12.5F, 17, 400}, value{13, 18, 600, Family::dm_sans, true}, badge{12, 16, 600};

inline constexpr float radius = 6, control_radius = 5, control_height = 34, rail_width = 134, topbar_height = 66, rail_head = 156,
    switch_width = 44, switch_height = 24;
}
