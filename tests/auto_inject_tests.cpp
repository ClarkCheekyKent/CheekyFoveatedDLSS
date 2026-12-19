// Auto Inject without a game: its steps and how they are kept, the text it looks
// for, keys sent to a window, and Windows OCR reading a window of this test.
#include "registry_scratch.hpp"
#include "../companion/auto_inject_run.hpp"
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace {
namespace ai = cheeky::companion::auto_inject;
void require(bool value, const std::string& message) { if (!value) throw std::runtime_error(message); }

void text_matching() {
    require(ai::words(L"PRESS ANY KEY to start!") == L" press any key to start ", "Words are lower case with one space around each");
    require(ai::words(L"  ...  ") == L" ", "No words, one space");
    const auto wanted = ai::phrases(L"Press any, new character;\nEXIT game,, ");
    require(wanted.size() == 3 && wanted[0] == L" press any " && wanted[1] == L" new character " && wanted[2] == L" exit game ", "Commas, semicolons and new lines separate phrases");
    const auto screen = ai::words(L"New Character  Additional Content\nExit Game\nPress any key to start");
    require(ai::all_visible(screen, wanted), "All phrases on screen");
    require(!ai::all_visible(screen, ai::phrases(L"press any, play mods")), "One missing phrase is not enough");
    require(!ai::all_visible(ai::words(L"Pressany key"), ai::phrases(L"press any")), "A phrase matches whole words only");
    require(!ai::all_visible(ai::words(L"press anything"), ai::phrases(L"press any")), "Not the start of a longer word");
    require(!ai::all_visible(screen, {}), "Nothing wanted never matches");
}

void validation() {
    using enum ai::Wait;
    using enum ai::Action;
    require(ai::problem(ai::press_any()).empty() && ai::problem(ai::inject_after_60()).empty(), "Templates are valid");
    require(!ai::problem(std::vector<ai::Step>{}).empty(), "No steps");
    require(!ai::problem({{delay, {}, 3, key}}).empty(), "The last step must inject");
    require(!ai::problem({{delay, {}, 3, inject}, {delay, {}, 3, inject}}).empty(), "Only one inject");
    require(!ai::problem({{text, L" ,, ", 3, inject}}).empty(), "Text wait without words");
    require(!ai::problem({{delay, {}, ai::longest_wait + 1, inject}}).empty(), "Too long");
    ai::Plan plan{true, {}, 300, ai::press_any()};
    require(!ai::problem(plan).empty(), "A plan needs an injector");
    plan.injector = L"C:\\UEVR\\UEVRInjector.exe";
    require(ai::problem(plan).empty(), "Complete plan");
    require(ai::press_any()[0].wait == text && ai::press_any()[0].action == key && ai::press_any()[0].key == VK_RETURN &&
        ai::press_any()[1].wait == delay && ai::press_any()[1].seconds == 3, "Press Any: Enter on the text, inject 3 s later");
    require(ai::inject_after_60().size() == 1 && ai::inject_after_60()[0].seconds == 60, "Inject after 60 s");
    require(ai::summary(ai::press_any()[0]) == L"Wait for \u201Cpress any\u201D, then press Enter", "Summary of a text step");
    require(ai::summary(ai::press_any()[1]) == L"Wait 3 s, then inject UEVR", "Summary of a delay step");
}

void json() {
    std::vector<ai::Step> steps{{ai::Wait::text, L"Say \"hi\" \\ caf\u00E9, \u65E5\u672C", 7, ai::Action::key, 'F', true}, {ai::Wait::delay, {}, 0, ai::Action::key, VK_SPACE, false},
        {ai::Wait::delay, {}, 60, ai::Action::inject, VK_RETURN, false}};
    const auto text = ai::to_json(steps);
    require(ai::from_json(text) == steps, "Steps come back as saved: " + text);
    require(ai::from_json("[]").empty() && ai::from_json("").empty() && ai::from_json("garbage").empty(), "Nothing from nothing");
    const auto odd = ai::from_json(R"([{"wait":"text","seconds":99999,"key":0,"action":"key"}])");
    require(odd.size() == 1 && odd[0].seconds == ai::longest_wait && odd[0].key == 1 && odd[0].action == ai::Action::key && odd[0].text.empty(), "Out of range values are held in range");
}

void registry() {
    RegistryScratch scratch(HKEY_CURRENT_USER);
    const auto empty = ai::load(L"Nothing.exe");
    require(!empty.enabled && empty.injector.empty() && empty.give_up == ai::default_give_up && empty.steps.empty(), "Defaults for a game never set up");
    require(!ai::is_set_up(empty), "A game never set up offers only its setup page");
    ai::Plan plan{true, L"C:\\UEVR\\UEVRInjector.exe", 600, ai::press_any()};
    require(ai::save(L"HogwartsLegacy.exe", plan), "Saved");
    require(ai::load(L"hogwartslegacy.exe") == plan, "Loaded as saved, whatever the case of the name");
    plan.enabled = false;
    require(ai::save(L"HogwartsLegacy.exe", plan) && ai::is_set_up(ai::load(L"hogwartslegacy.exe")) && !ai::load(L"hogwartslegacy.exe").enabled, "Turned off, it stays set up");
    require(ai::save(L"acr.exe", {false, L"D:\\Other\\UEVRInjector.exe", 120, ai::inject_after_60()}), "Saved another");
    require(ai::save(L"empty.exe", {true, {}, 300, {}}), "Saved one without steps");
    const auto others = ai::games_with_steps(L"HOGWARTSLEGACY.EXE");
    require(others == std::vector<std::wstring>{L"acr.exe"}, "Copy from lists other games with steps");
    require(ai::games_with_steps(L"none.exe").size() == 2, "Both games with steps");
    ai::Plan copy{true, L"x", 300, {}};
    ai::copy_from(copy, ai::load(L"acr.exe"));
    require(copy.enabled && copy.injector == L"D:\\Other\\UEVRInjector.exe" && copy.give_up == 120 && copy.steps == ai::inject_after_60(), "Copy takes steps, injector and give-up time, not whether it is on");
    const DWORD wild = 5;
    RegSetKeyValueW(HKEY_CURRENT_USER, ai::game_key(L"acr.exe").c_str(), L"GiveUp", REG_DWORD, &wild, sizeof(wild));
    require(ai::load(L"acr.exe").give_up == ai::shortest_give_up, "Give-up time held in range");

    require(ai::injectors().empty(), "No injectors yet");
    require(ai::add_injector(L"C:\\B\\UEVRInjector.exe") && ai::add_injector(L"C:\\A\\UEVRInjector.exe") && ai::add_injector(L"c:\\b\\uevrinjector.exe"), "Added");
    require(ai::injectors() == std::vector<std::wstring>{L"C:\\B\\UEVRInjector.exe", L"C:\\A\\UEVRInjector.exe"}, "Each once, in the order added");
}

void injector_files() {
    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    const auto folder = std::filesystem::path(temp) / (L"CheekyAutoInject-" + std::to_wstring(GetCurrentProcessId()));
    std::filesystem::create_directories(folder);
    const auto program = folder / L"UEVRInjector.exe";
    std::ofstream(program) << "x";
    require(!ai::is_injector(program), "Without UEVRBackend.dll it is not UEVR's injector");
    std::ofstream(folder / L"UEVRBackend.dll") << "x";
    require(ai::is_injector(program), "With UEVRBackend.dll beside it, it is");
    require(!ai::is_injector(folder / L"Missing.exe"), "A missing file is not");
    std::error_code ignored;
    std::filesystem::remove_all(folder, ignored);
}

// A window showing big text, standing in for a game.
std::wstring shown_text = L"PRESS ANY KEY TO START";
struct Received { UINT message; WPARAM key; LPARAM lparam; };
std::vector<Received> received;
LRESULT CALLBACK test_window(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_KEYDOWN || message == WM_KEYUP || message == WM_SYSKEYDOWN || message == WM_SYSKEYUP) { received.push_back({message, wparam, lparam}); return 0; }
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        const auto dc = BeginPaint(window, &paint);
        RECT r{};
        GetClientRect(window, &r);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        const auto font = CreateFontW(64, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        const auto old = SelectObject(dc, font);
        SetTextColor(dc, RGB(255, 255, 255));
        SetBkMode(dc, TRANSPARENT);
        DrawTextW(dc, shown_text.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old);
        DeleteObject(font);
        EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
void pump() { MSG message{}; while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); } }

void window_tests() {
    WNDCLASSW type{};
    type.lpfnWndProc = test_window; type.hInstance = GetModuleHandleW(nullptr); type.lpszClassName = L"CheekyAutoInjectTest";
    RegisterClassW(&type);
    // Not activated, so it does not take the keyboard from whatever is in front.
    const auto window = CreateWindowExW(WS_EX_NOACTIVATE, type.lpszClassName, L"Auto Inject test", WS_OVERLAPPEDWINDOW, 40, 40, 1000, 300, nullptr, nullptr, type.hInstance, nullptr);
    require(window != nullptr, "Test window");
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);
    pump();

    using namespace ai::detail;
    const auto self = cheeky::companion::module_file().filename().wstring();
    const auto mine = processes_named(self);
    require(std::find(mine.begin(), mine.end(), GetCurrentProcessId()) != mine.end(), "Finds its own process by name");
    require(main_window(GetCurrentProcessId()) == window, "Its window is the main one");
    const auto loaded = has_module(GetCurrentProcessId(), L"KERNEL32.DLL");
    require(loaded && *loaded, "Sees its own DLLs");
    const auto missing = has_module(GetCurrentProcessId(), L"UEVRBackend.dll");
    require(missing && !*missing, "UEVR is not in it");

    // Exactly what post_enter() in HogwartsStartScreen.cpp posts, which works in the game.
    const auto scan = MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC);
    const auto down = static_cast<LPARAM>((scan << 16) | 1U), up = down | static_cast<LPARAM>(0xC0000000U);
    press(window, VK_RETURN, false);
    pump();
    require(received.size() == 2, "Enter is two messages");
    require(received[0].message == WM_KEYDOWN && received[0].key == VK_RETURN && received[0].lparam == down, "Key down as post_enter() sends it");
    require(received[1].message == WM_KEYUP && received[1].key == VK_RETURN && received[1].lparam == up, "Key up as post_enter() sends it");
    for (const auto& one : received) require((one.lparam & (1 << 29)) == 0 && (one.lparam & (1 << 24)) == 0, "Enter carries no Alt and is not an extended key");

    // A posted release of Alt clears an Alt the game thinks is still held, and is itself no Alt press.
    received.clear();
    const auto release = alt_release();
    PostMessageW(window, release.message, release.key, release.lparam);
    pump();
    require(received.size() == 1 && received[0].message == WM_KEYUP && received[0].key == VK_MENU, "Alt release is a plain key up");
    require((received[0].lparam & 0xC0000000) == 0xC0000000 && (received[0].lparam & (1 << 29)) == 0 && (received[0].lparam & 0xFFFF) == 1, "Alt release: up, no context bit, count 1");

    // Arrows are extended keys, as a keyboard sends them; nothing else is.
    const auto arrow = key_messages(VK_UP);
    require((arrow[0].lparam & (1 << 24)) != 0 && arrow[0].message == WM_KEYDOWN && arrow[1].message == WM_KEYUP, "Arrows are extended keys");
    for (const auto& one : ai::keys) for (const auto& message : key_messages(one.key))
        require(message.message != WM_SYSKEYDOWN && message.message != WM_SYSKEYUP && (message.lparam & (1 << 29)) == 0, "No key is sent with Alt");

    std::wstring error;
    auto reader = cheeky::companion::screen_text::open(window, error);
    if (!reader) { std::printf("Skipped OCR: %ls\n", error.c_str()); DestroyWindow(window); return; }
    std::wstring words;
    bool seen = false;
    for (int i = 0; i < 80 && !seen; ++i) {
        pump();
        if (reader->read(words, error)) seen = ai::all_visible(words, ai::phrases(L"press any"));
        require(error.empty(), "OCR: " + ai::utf8(error));
        Sleep(125);
    }
    require(seen, "OCR reads the window's text, got:" + ai::utf8(words));
    shown_text = L"NEW CHARACTER    EXIT GAME";
    InvalidateRect(window, nullptr, TRUE);
    seen = false;
    for (int i = 0; i < 80 && !seen; ++i) {
        pump();
        if (reader->read(words, error)) seen = ai::all_visible(words, ai::phrases(L"exit game, new character")) && !ai::all_visible(words, ai::phrases(L"press any"));
        Sleep(125);
    }
    require(seen, "OCR follows the window's changes, got:" + ai::utf8(words));
    reader.reset();
    DestroyWindow(window);
    pump();
}
}

void log_file() {
    wchar_t temporary[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temporary);
    const auto folder = std::filesystem::path(temporary) / (L"CheekyAutoInjectLog-" + std::to_wstring(GetCurrentProcessId()));
    wchar_t saved[32768]{};
    const auto had = GetEnvironmentVariableW(L"LOCALAPPDATA", saved, 32768);
    SetEnvironmentVariableW(L"LOCALAPPDATA", folder.c_str());
    ai::detail::log_line(L"HogwartsLegacy.exe", L"Pressed Enter.");
    ai::detail::log_line(L"HogwartsLegacy.exe", L"UEVR loaded.");
    SetEnvironmentVariableW(L"LOCALAPPDATA", had ? saved : nullptr);
    const auto file = folder / L"CheekyFoveatedDLSS" / L"HogwartsLegacy" / L"CheekyAutoInject.log";
    std::ifstream in(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::error_code ignored;
    std::filesystem::remove_all(folder, ignored);
    require(text.find("Pressed Enter.\r\n") != std::string::npos && text.find("UEVR loaded.\r\n") > text.find("Pressed Enter."), "The log is in the game's settings folder, in order: " + text);
}

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const std::pair<const char*, void (*)()> tests[]{{"text matching", text_matching}, {"validation", validation}, {"json", json},
        {"registry", registry}, {"injector files", injector_files}, {"log", log_file}, {"window, keys and OCR", window_tests}};
    int failed = 0;
    for (const auto& [name, test] : tests) {
        try { test(); std::printf("PASS %s\n", name); }
        catch (const std::exception& error) { ++failed; std::printf("FAIL %s: %s\n", name, error.what()); }
    }
    std::printf(failed ? "%d failed\n" : "All Auto Inject tests passed\n", failed);
    return failed ? 1 : 0;
}
