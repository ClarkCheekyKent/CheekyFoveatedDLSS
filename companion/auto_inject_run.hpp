#pragma once
// Carries out a game's Auto Inject steps after Launch: starts the game unless it
// runs, waits for its window, works through the steps, then starts UEVR's
// injector minimised and attached to the game. It never closes the game. See
// ../../UEVR/Start-HogwartsLegacyVR.ps1 and Restart-UEVRInjector.ps1, which this
// replaces.
#include "auto_inject.hpp"
#include "launch.hpp"
#include "screen_text.hpp"
#include <UIAutomation.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <optional>
#include <thread>
#include <tlhelp32.h>
#pragma comment(lib, "oleaut32.lib")

namespace cheeky::companion::auto_inject {
enum class Stage { launching, reading, key_sent, waiting, injecting, done, already, failed, gave_up, cancelled };
struct Progress { Stage stage{}; int seconds{}; std::wstring reason; };
using Report = std::function<void(Progress)>;

namespace detail {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
struct Stop { Stage stage; std::wstring reason; };

inline std::vector<DWORD> processes_named(const std::wstring& name) {
    std::vector<DWORD> found;
    const Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) return found;
    PROCESSENTRY32W entry{sizeof(entry)};
    for (bool more = Process32FirstW(snapshot.value, &entry); more; more = Process32NextW(snapshot.value, &entry))
        if (_wcsicmp(entry.szExeFile, name.c_str()) == 0) found.push_back(entry.th32ProcessID);
    return found;
}
// The window a person would call the program's: visible, top-level, with a size.
inline HWND main_window(DWORD pid) {
    struct Search { DWORD pid; HWND found; } search{pid, nullptr};
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        auto& s = *reinterpret_cast<Search*>(data);
        DWORD owner{};
        GetWindowThreadProcessId(window, &owner);
        RECT r{};
        if (owner != s.pid || !IsWindowVisible(window) || GetWindow(window, GW_OWNER) || (GetWindowLongW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) ||
            !GetWindowRect(window, &r) || r.right - r.left < 64 || r.bottom - r.top < 64) return TRUE;
        s.found = window;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.found;
}
// Whether the process has this DLL loaded. Nothing when Windows does not let the Companion look.
inline std::optional<bool> has_module(DWORD pid, const wchar_t* name) {
    Handle snapshot;
    for (int attempt = 0; attempt < 5 && !snapshot; ++attempt) {
        snapshot.reset(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
        if (!snapshot && GetLastError() != ERROR_BAD_LENGTH) break;
    }
    if (!snapshot) return GetLastError() == ERROR_ACCESS_DENIED ? std::nullopt : std::optional<bool>(false);
    MODULEENTRY32W entry{sizeof(entry)};
    for (bool more = Module32FirstW(snapshot.value, &entry); more; more = Module32NextW(snapshot.value, &entry))
        if (_wcsicmp(entry.szModule, name) == 0) return true;
    return false;
}
inline bool elevated(HANDLE process) {
    HANDLE token{};
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elevation{};
    DWORD bytes{};
    const bool result = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &bytes) && elevation.TokenIsElevated;
    CloseHandle(token);
    return result;
}
inline std::wstring image_path(HANDLE process) {
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &size)) return {};
    path.resize(size);
    return path;
}
inline constexpr wchar_t not_elevated[] = L"runs as administrator and Cheeky Companion does not. Run them the same way.";

inline void press(HWND window, unsigned key, bool front) {
    const auto scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
    const bool extended = key == VK_UP || key == VK_DOWN || key == VK_LEFT || key == VK_RIGHT;
    if (front) {
        if (IsIconic(window)) ShowWindow(window, SW_RESTORE);
        // Windows lets a program bring another to the front while it shares the input of the one in front.
        const auto foreground_thread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr), own = GetCurrentThreadId();
        const bool attached = foreground_thread && foreground_thread != own && AttachThreadInput(own, foreground_thread, TRUE);
        SetForegroundWindow(window);
        if (attached) AttachThreadInput(own, foreground_thread, FALSE);
        Sleep(150);
        if (GetForegroundWindow() == window) { // Otherwise the key would go to whatever is in front.
            INPUT input[2]{};
            for (auto& one : input) { one.type = INPUT_KEYBOARD; one.ki.wVk = static_cast<WORD>(key); one.ki.wScan = static_cast<WORD>(scan); one.ki.dwFlags = extended ? KEYEVENTF_EXTENDEDKEY : 0; }
            input[1].ki.dwFlags |= KEYEVENTF_KEYUP;
            SendInput(2, input, sizeof(INPUT));
            return;
        }
    }
    const auto down = static_cast<LPARAM>((scan << 16) | 1U | (extended ? 1U << 24 : 0U));
    PostMessageW(window, WM_KEYDOWN, key, down);
    PostMessageW(window, WM_KEYUP, key, down | static_cast<LPARAM>(0xC0000000U));
}

// ---- UEVR's injector ----
// The open copy of this injector, if one is. Throws when that cannot be told.
inline DWORD open_injector(const std::filesystem::path& injector) {
    DWORD matching{};
    for (const auto pid : processes_named(injector.filename().wstring())) {
        const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
        const auto path = process ? image_path(process.value) : std::wstring{};
        if (path.empty()) throw Stop{Stage::failed, L"An open UEVR injector could not be checked. It may run as administrator; run Cheeky Companion the same way."};
        if (lower(path) != lower(injector.wstring())) continue;
        if (matching) throw Stop{Stage::failed, L"Several copies of this UEVR injector are open. Close all but one."};
        matching = pid;
    }
    return matching;
}
inline std::wstring element_name(IUIAutomation& automation, IUIAutomationElement& root, const wchar_t* id) {
    VARIANT value{};
    value.vt = VT_BSTR;
    value.bstrVal = SysAllocString(id);
    Microsoft::WRL::ComPtr<IUIAutomationCondition> condition;
    Microsoft::WRL::ComPtr<IUIAutomationElement> element;
    std::wstring name;
    if (SUCCEEDED(automation.CreatePropertyCondition(UIA_AutomationIdPropertyId, value, &condition)) &&
        SUCCEEDED(root.FindFirst(TreeScope_Descendants, condition.Get(), &element)) && element) {
        BSTR text{};
        if (SUCCEEDED(element->get_CurrentName(&text)) && text) { name = text; SysFreeString(text); }
        else name = L"?"; // Found, but nameless.
    }
    VariantClear(&value);
    return name;
}
// Closes an open injector that is doing nothing, so one started for this game
// takes its place. False: it already waits for this game. Throws when it is busy.
inline bool close_idle_injector(DWORD pid, const std::wstring& game, const std::atomic<bool>& cancel) {
    const Handle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return true;
    const auto exited = [&] { return WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0; };
    const auto deadline = Clock::now() + 12s;
    HWND window{};
    while (!(window = main_window(pid))) {
        if (exited()) return true;
        if (cancel) throw Stop{Stage::cancelled, {}};
        if (Clock::now() > deadline) throw Stop{Stage::failed, L"The open UEVR injector shows no window. Close it, then try again."};
        Sleep(200);
    }
    Microsoft::WRL::ComPtr<IUIAutomation> automation;
    Microsoft::WRL::ComPtr<IUIAutomationElement> root;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation))) || FAILED(automation->ElementFromHandle(window, &root)) || !root)
        throw Stop{Stage::failed, L"Could not look at the open UEVR injector. Close it, then try again."};
    while (Clock::now() < deadline) {
        if (exited()) return true;
        if (cancel) throw Stop{Stage::cancelled, {}};
        const auto action = element_name(*automation.Get(), *root.Get(), L"m_injectButton");
        const auto connection = element_name(*automation.Get(), *root.Get(), L"m_connectionStatus");
        if (!action.empty() && !connection.empty()) {
            if (connection.starts_with(L"Connected") || action == L"Terminate Connected Process")
                throw Stop{Stage::failed, L"The open UEVR injector is connected to a game. It was left open."};
            if (lower(action) == lower(L"Waiting for " + game + L"...")) return false;
            if (action.starts_with(L"Waiting for ") && action != L"Waiting for Process")
                throw Stop{Stage::failed, L"The open UEVR injector is already waiting for another game. It was left open."};
            if (connection == L"No UEVR instance detected." && (action == L"Inject" || action == L"Waiting for Process")) {
                PostMessageW(window, WM_CLOSE, 0, 0);
                if (WaitForSingleObject(process.value, 5000) == WAIT_OBJECT_0) return true;
                throw Stop{Stage::failed, L"The open UEVR injector did not close. Close it, then try again."};
            }
        }
        Sleep(200);
    }
    throw Stop{Stage::failed, L"Could not tell whether the open UEVR injector is busy. If it runs as administrator, run Cheeky Companion the same way."};
}
inline void start_injector(const std::filesystem::path& injector, const std::wstring& game) {
    std::wstring command = L"\"" + injector.wstring() + L"\" --attach=" + game;
    const auto folder = injector.parent_path().wstring();
    STARTUPINFOW startup{sizeof(startup)};
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_SHOWMINNOACTIVE;
    PROCESS_INFORMATION started{};
    if (!CreateProcessW(injector.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(), &startup, &started)) {
        const auto error = GetLastError();
        if (error == ERROR_ELEVATION_REQUIRED) throw Stop{Stage::failed, L"UEVR's injector asks to run as administrator. Run Cheeky Companion as administrator too."};
        throw Stop{Stage::failed, L"Windows could not start UEVR's injector (error " + std::to_wstring(error) + L")."};
    }
    CloseHandle(started.hThread);
    CloseHandle(started.hProcess);
}

struct Runner {
    const std::wstring& executable;
    const Plan& plan;
    const std::atomic<bool>& cancel;
    const Report& report;
    Clock::time_point deadline;
    DWORD pid{};
    HWND window{};
    Handle process;

    void say(Stage stage, int seconds = 0) { report({stage, seconds, {}}); }
    // The game: a process of this name with a window.
    bool find_game() {
        for (const auto candidate : processes_named(executable))
            if (const auto found = main_window(candidate)) {
                pid = candidate; window = found;
                process.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
                return true;
            }
        return false;
    }
    void check() {
        if (cancel) throw Stop{Stage::cancelled, {}};
        if (Clock::now() > deadline)
            throw Stop{Stage::gave_up, L"The steps were not done after " + std::to_wstring(plan.give_up / 60) + L" min, so UEVR was not started. The game keeps running."};
        if (process && WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0) {
            // A launcher can hand over to another process of the same name.
            process.reset();
            for (const auto until = Clock::now() + 10s; Clock::now() < until; Sleep(250)) {
                if (cancel) throw Stop{Stage::cancelled, {}};
                if (find_game()) return;
            }
            throw Stop{Stage::failed, L"The game closed."};
        }
        if (window && !IsWindow(window) && !find_game()) window = nullptr;
    }
    void wait(Clock::duration time) {
        for (const auto until = Clock::now() + time; Clock::now() < until;) {
            check();
            Sleep(static_cast<DWORD>(std::clamp<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count(), 1, 100)));
        }
    }
    void count_down(int seconds) {
        for (int left = seconds; left > 0; --left) { say(Stage::waiting, left); wait(1s); }
    }
    void stop_if_loaded() {
        const auto loaded = has_module(pid, L"UEVRBackend.dll");
        if (!loaded) throw Stop{Stage::failed, L"The game " + std::wstring(not_elevated)};
        if (*loaded) throw Stop{Stage::already, L"UEVR is already loaded in the game."};
    }
    // Waits until every phrase is on screen. Then returns the reader, for a second look.
    std::unique_ptr<screen_text::Reader> wait_for_text(const std::vector<std::wstring>& wanted) {
        say(Stage::reading);
        std::wstring error;
        auto reader = screen_text::open(window, error);
        if (!reader) throw Stop{Stage::failed, error};
        for (;;) {
            check();
            std::wstring words;
            if (reader->read(words, error) && all_visible(words, wanted)) return reader;
            if (!error.empty()) throw Stop{Stage::failed, error};
            wait(250ms);
        }
    }
    // Whether the phrases are still there, from a fresh picture.
    bool still_visible(screen_text::Reader& reader, const std::vector<std::wstring>& wanted) {
        std::wstring words, error;
        for (const auto until = Clock::now() + 1500ms; Clock::now() < until; wait(100ms))
            if (reader.read(words, error)) return all_visible(words, wanted);
        return false;
    }
    void inject() {
        say(Stage::injecting);
        stop_if_loaded();
        const std::filesystem::path injector(plan.injector);
        if (!is_injector(injector)) throw Stop{Stage::failed, L"UEVR's injector is not at " + injector.wstring() + L" any more. Choose it again in Set up Auto Inject."};
        // As the game spells itself, for UEVR's --attach.
        const auto image = process ? std::filesystem::path(image_path(process.value)).filename().wstring() : std::wstring{};
        const auto game = image.empty() ? executable : image;
        bool start = true;
        if (const auto open = open_injector(injector)) {
            start = close_idle_injector(open, game, cancel);
            check();
            stop_if_loaded();
        }
        if (start) start_injector(injector, game);
        // It attaches by itself; done once UEVR is in the game.
        for (const auto until = Clock::now() + 45s; Clock::now() < until; wait(500ms)) {
            check();
            if (const auto loaded = has_module(pid, L"UEVRBackend.dll"); loaded && *loaded) return;
        }
        throw Stop{Stage::failed, L"UEVR's injector started, but UEVR did not load in the game. Look at the injector's window, which is minimised."};
    }
    void run() {
        deadline = Clock::now() + std::chrono::seconds(plan.give_up);
        say(Stage::launching);
        if (!find_game() && processes_named(executable).empty()) {
            std::wstring problem;
            // Starting a program from Windows' shell wants a single-threaded apartment.
            std::thread([&] {
                const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                problem = launch(executable);
                if (SUCCEEDED(initialized)) CoUninitialize();
            }).join();
            if (!problem.empty() && problem != L"The game is already running") throw Stop{Stage::failed, problem};
        }
        while (!window) { check(); if (!find_game()) wait(500ms); }
        {
            const Handle query(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            if (query && elevated(query.value) && !elevated(GetCurrentProcess())) throw Stop{Stage::failed, L"The game " + std::wstring(not_elevated)};
        }
        for (std::size_t i = 0; i < plan.steps.size(); ++i) {
            const auto& step = plan.steps[i];
            check();
            stop_if_loaded();
            std::unique_ptr<screen_text::Reader> reader;
            const auto wanted = phrases(step.text);
            if (step.wait == Wait::text) reader = wait_for_text(wanted);
            count_down(step.seconds);
            if (step.action == Action::inject) { inject(); return; }
            stop_if_loaded();
            press(window, step.key, step.front);
            say(Stage::key_sent);
            if (reader) { // Pressed in the background, a key can be lost; once more when the game is in front.
                wait(2s);
                if (still_visible(*reader, wanted) && GetForegroundWindow() == window) { press(window, step.key, step.front); say(Stage::key_sent); }
            } else wait(500ms);
        }
        throw Stop{Stage::failed, L"No step injects UEVR."};
    }
};
}

// The whole thing, on the calling thread, which it puts in the multithreaded apartment.
inline void run(const std::wstring& executable, const Plan& plan, const std::atomic<bool>& cancel, const Report& report) {
    const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Progress last{Stage::done, 0, {}};
    try {
        if (const auto wrong = problem(plan); !wrong.empty()) throw detail::Stop{Stage::failed, wrong};
        detail::Runner{executable, plan, cancel, report, {}}.run();
    } catch (const detail::Stop& stop) {
        last = {stop.stage, 0, stop.reason};
    } catch (const std::exception& error) {
        last = {Stage::failed, 0, L"Auto Inject stopped: " + from_utf8(error.what())};
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    report(last);
}
}
