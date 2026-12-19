#pragma once
// Auto Inject: what Launch does for a UEVR game after starting it. A short list
// of steps, each a wait and then an action, ending with UEVR's injector being
// started and attached. This file holds the choices and how they are kept;
// auto_inject_run.hpp carries them out.
#include "json.hpp"
#include "../shared/companion.hpp"
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

namespace cheeky::companion::auto_inject {
inline constexpr wchar_t settings_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\AutoInject";
inline constexpr wchar_t injectors_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\Injectors";
inline constexpr int default_give_up = 300, shortest_give_up = 60, longest_give_up = 3600, longest_wait = 600;

enum class Wait { delay, text };
enum class Action { key, inject };
struct Step {
    Wait wait{Wait::delay};
    std::wstring text;  // Phrases, separated by commas or new lines; all must be on screen at once.
    int seconds{3};     // The delay, or with text the extra wait after it shows.
    Action action{Action::inject};
    unsigned key{0x0D}; // A virtual key; Enter by default.
    bool front{};       // Bring the game to the front and press it there, instead of posting it.
    bool operator==(const Step&) const = default;
};
struct Plan {
    bool enabled{};
    std::wstring injector; // UEVRInjector.exe.
    int give_up{default_give_up}; // Seconds from Launch.
    std::vector<Step> steps;
    bool operator==(const Plan&) const = default;
};

// ---- Keys ----
struct KeyName { unsigned key; const wchar_t* name; };
inline constexpr KeyName keys[]{{0x0D, L"Enter"}, {0x20, L"Space"}, {0x1B, L"Escape"}, {0x09, L"Tab"}, {'E', L"E"}, {'F', L"F"},
    {'A', L"A"}, {'X', L"X"}, {'Y', L"Y"}, {0x26, L"Up"}, {0x28, L"Down"}, {0x25, L"Left"}, {0x27, L"Right"}};
inline std::wstring key_name(unsigned key) {
    for (const auto& known : keys) if (known.key == key) return known.name;
    return L"Key " + std::to_wstring(key);
}

// ---- Text on screen ----
// Lower-case letters and digits, each word with one space before and after, as
// read from the screen or typed by the user. A phrase is found as whole words.
inline std::wstring words(std::wstring_view text) {
    std::wstring out = L" ";
    for (const auto c : text) {
        if (std::iswalnum(c)) out += static_cast<wchar_t>(std::towlower(c));
        else if (out.back() != L' ') out += L' ';
    }
    if (out.back() != L' ') out += L' ';
    return out;
}
inline std::vector<std::wstring> phrases(std::wstring_view text) {
    std::vector<std::wstring> found;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i < text.size() && text[i] != L',' && text[i] != L'\n' && text[i] != L'\r' && text[i] != L';') continue;
        if (const auto phrase = words(text.substr(start, i - start)); phrase.size() > 1) found.push_back(phrase);
        start = i + 1;
    }
    return found;
}
// Every phrase is on the screen. `screen` comes from words().
inline bool all_visible(const std::wstring& screen, const std::vector<std::wstring>& wanted) {
    return !wanted.empty() && std::all_of(wanted.begin(), wanted.end(), [&](const std::wstring& phrase) { return screen.find(phrase) != screen.npos; });
}

// ---- Checks ----
// Empty when the steps can run; otherwise what to fix.
inline std::wstring problem(const std::vector<Step>& steps) {
    if (steps.empty()) return L"Add a step that injects UEVR.";
    for (std::size_t i = 0; i < steps.size(); ++i) {
        const auto& step = steps[i];
        if (step.wait == Wait::text && phrases(step.text).empty()) return L"Step " + std::to_wstring(i + 1) + L" waits for text, but none is given.";
        if (step.seconds < 0 || step.seconds > longest_wait) return L"Step " + std::to_wstring(i + 1) + L" waits too long.";
        if (step.action == Action::inject && i + 1 != steps.size()) return L"Only the last step can inject UEVR.";
    }
    if (steps.back().action != Action::inject) return L"The last step must inject UEVR.";
    return {};
}
// Its setup page was finished once: only then can it be turned on and off from the menu.
inline bool is_set_up(const Plan& plan) { return !plan.steps.empty(); }
inline std::wstring problem(const Plan& plan) {
    if (plan.injector.empty()) return L"Choose UEVR's injector.";
    return problem(plan.steps);
}

// ---- Templates ----
inline std::vector<Step> press_any() {
    return {{Wait::text, L"press any", 0, Action::key, 0x0D, false}, {Wait::delay, {}, 3, Action::inject}};
}
inline std::vector<Step> inject_after_60() { return {{Wait::delay, {}, 60, Action::inject}}; }

// What a step does, in a few words.
inline std::wstring summary(const Step& step) {
    std::wstring wait;
    if (step.wait == Wait::delay) wait = L"Wait " + std::to_wstring(step.seconds) + L" s";
    else {
        const auto shown = phrases(step.text);
        if (shown.empty()) wait = L"Wait for text";
        else {
            auto first = shown.front().substr(1, shown.front().size() - 2);
            wait = L"Wait for \u201C" + first + L"\u201D" + (shown.size() > 1 ? L" +" + std::to_wstring(shown.size() - 1) : L"");
        }
    }
    return wait + L", then " + (step.action == Action::inject ? std::wstring(L"inject UEVR") : L"press " + key_name(step.key));
}

// ---- Kept as JSON ----
inline std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}
inline std::wstring from_utf8(std::string_view text) {
    if (text.empty()) return {};
    const auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}
inline std::string json_string(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (static_cast<unsigned char>(c) < 0x20) out += ' ';
        else out += c;
    }
    return out + '"';
}
inline std::string to_json(const std::vector<Step>& steps) {
    std::string out = "[";
    for (const auto& step : steps) {
        if (out.size() > 1) out += ',';
        out += "{\"wait\":";
        out += step.wait == Wait::text ? "\"text\"" : "\"delay\"";
        out += ",\"text\":" + json_string(utf8(step.text));
        out += ",\"seconds\":" + std::to_string(step.seconds);
        out += ",\"action\":";
        out += step.action == Action::inject ? "\"inject\"" : "\"key\"";
        out += ",\"key\":" + std::to_string(step.key);
        out += ",\"front\":";
        out += step.front ? "true" : "false";
        out += '}';
    }
    return out + ']';
}
inline std::vector<Step> from_json(std::string_view text) {
    std::vector<Step> steps;
    for (const auto object : json_objects(text)) {
        Step step;
        step.wait = json_text(json_member(object, "wait")) == "text" ? Wait::text : Wait::delay;
        step.text = from_utf8(json_text(json_member(object, "text")));
        step.seconds = std::clamp(static_cast<int>(parse_number(json_member(object, "seconds"))), 0, longest_wait);
        step.action = json_text(json_member(object, "action")) == "key" ? Action::key : Action::inject;
        if (const auto key = json_member(object, "key"); !key.empty()) step.key = static_cast<unsigned>(std::clamp(parse_number(key), 1.0, 254.0));
        step.front = json_member(object, "front") == "true";
        steps.push_back(std::move(step));
    }
    return steps;
}

// ---- Kept in the registry ----
inline std::wstring game_key(const std::wstring& executable, const wchar_t* root = settings_key) { return std::wstring(root) + L'\\' + lower(executable); }
inline DWORD registry_number(const std::wstring& key, const wchar_t* name, DWORD fallback) {
    DWORD value{}, bytes = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS ? value : fallback;
}
inline Plan load(const std::wstring& executable, const wchar_t* root = settings_key) {
    const auto key = game_key(executable, root);
    Plan plan;
    plan.enabled = registry_number(key, L"Enabled", 0) != 0;
    plan.injector = registry_text(HKEY_CURRENT_USER, key.c_str(), L"Injector");
    plan.give_up = std::clamp(static_cast<int>(registry_number(key, L"GiveUp", default_give_up)), shortest_give_up, longest_give_up);
    plan.steps = from_json(utf8(registry_text(HKEY_CURRENT_USER, key.c_str(), L"Steps")));
    return plan;
}
inline bool save(const std::wstring& executable, const Plan& plan, const wchar_t* root = settings_key) {
    const auto key = game_key(executable, root);
    const DWORD enabled = plan.enabled, give_up = static_cast<DWORD>(plan.give_up);
    const auto steps = from_utf8(to_json(plan.steps));
    const auto text = [&](const wchar_t* name, const std::wstring& value) {
        return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, value.c_str(), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    };
    return RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"Enabled", REG_DWORD, &enabled, sizeof(enabled)) == ERROR_SUCCESS &&
        RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), L"GiveUp", REG_DWORD, &give_up, sizeof(give_up)) == ERROR_SUCCESS &&
        text(L"Injector", plan.injector) && text(L"Steps", steps);
}

// Games other than `except` that have steps saved, by executable name.
inline std::vector<std::wstring> games_with_steps(const std::wstring& except, const wchar_t* root = settings_key) {
    std::vector<std::wstring> found;
    HKEY opened{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, root, 0, KEY_READ, &opened) != ERROR_SUCCESS) return found;
    for (DWORD i = 0;; ++i) {
        wchar_t name[256]{};
        DWORD length = ARRAYSIZE(name);
        if (RegEnumKeyExW(opened, i, name, &length, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        if (lower(name) != lower(except) && !load(name, root).steps.empty()) found.push_back(lower(name));
    }
    RegCloseKey(opened);
    std::sort(found.begin(), found.end());
    return found;
}
// Takes another game's steps, injector and give-up time. Whether it is on stays.
inline void copy_from(Plan& into, const Plan& from) {
    into.steps = from.steps;
    into.injector = from.injector;
    into.give_up = from.give_up;
}

// ---- UEVR's injectors ----
// A folder with UEVR's backend beside the program.
inline bool is_injector(const std::filesystem::path& program) {
    std::error_code error;
    return std::filesystem::is_regular_file(program, error) && std::filesystem::is_regular_file(program.parent_path() / L"UEVRBackend.dll", error);
}
// Those added before, one value per path, in the order they were added.
inline std::vector<std::wstring> injectors(const wchar_t* key = injectors_key) {
    std::vector<std::pair<DWORD, std::wstring>> found;
    HKEY opened{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, key, 0, KEY_READ, &opened) != ERROR_SUCCESS) return {};
    for (DWORD i = 0;; ++i) {
        wchar_t name[32768]{};
        DWORD length = ARRAYSIZE(name), type{}, value{}, bytes = sizeof(value);
        if (RegEnumValueW(opened, i, name, &length, nullptr, &type, reinterpret_cast<BYTE*>(&value), &bytes) != ERROR_SUCCESS) break;
        found.emplace_back(type == REG_DWORD ? value : 0, name);
    }
    RegCloseKey(opened);
    std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::wstring> paths;
    for (auto& [order, path] : found) paths.push_back(std::move(path));
    return paths;
}
inline bool add_injector(const std::wstring& program, const wchar_t* key = injectors_key) {
    const auto known = injectors(key);
    if (std::any_of(known.begin(), known.end(), [&](const std::wstring& path) { return lower(path) == lower(program); })) return true;
    const DWORD order = static_cast<DWORD>(known.size() + 1);
    return RegSetKeyValueW(HKEY_CURRENT_USER, key, program.c_str(), REG_DWORD, &order, sizeof(order)) == ERROR_SUCCESS;
}
}
