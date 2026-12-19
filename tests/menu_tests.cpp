// The menu in the game, against a made-up runtime. Runs on the CPU (WARP), with
// no window. Usage: CheekyOverlayTests --menu [folder for pictures]
#include "../standalone/menu.hpp"
#include "../companion/client.hpp"
#include "../companion/pages.hpp"
#include "../shared/performance_numbers.hpp"
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using Microsoft::WRL::ComPtr;
using namespace cheeky::standalone;

namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
cheeky::foveated_dlss::Settings settings;
std::string extra, last_command;
bool measured{}; // Reports what a running game reports.
unsigned commands{}, watches{};
bool running_dlss{true};

bool command(std::uint64_t, const char* text) {
    ++commands;
    const std::string all = text;
    const auto action = all.find('\n', 2) + 1, payload = all.find('\n', action);
    last_command = all.substr(action);
    const auto name = all.substr(action, payload - action);
    if (name == "set") {
        std::istringstream lines(all.substr(payload + 1));
        for (std::string line; std::getline(lines, line);) {
            const auto split = line.find('=');
            if (!cheeky::foveated_dlss::set_named_setting(settings, std::string_view(line).substr(0, split), std::string_view(line).substr(split + 1))) return false;
        }
        return true;
    }
    if (name.starts_with("defaults_")) return cheeky::foveated_dlss::reset_settings_group(settings, std::string_view(name).substr(9));
    return name == "report_folder" || name == "report_issue" || name == "retry_nr";
}
std::string sample() {
    std::string text =
#include "sample_stats.inl"
    ;
    std::erase(text, '\n');
    return ',' + text;
}
bool snapshot(char* out, std::uint32_t capacity) {
    std::string json = "{\"protocol\":1,\"ready\":true,\"renderer\":1,\"message\":\"Ready.\",\"nr\":\"Running\",\"game_dlss\":{\"state\":\"" + std::string(running_dlss ? "active" : "not_used") +
        "\"}" + (measured ? sample() : ",\"fg\":{\"state\":\"Running\",\"cadence\":{\"valid\":true,\"game_fps\":45.2,\"unique_fps\":89.9}}") + extra + ",\"settings\":{";
    std::istringstream lines(cheeky::foveated_dlss::serialize_settings(settings));
    bool first = true;
    for (std::string line; std::getline(lines, line);) {
        const auto split = line.find('=');
        if (split == line.npos) continue;
        json += (first ? "\"" : ",\"") + line.substr(0, split) + "\":" + line.substr(split + 1);
        first = false;
    }
    json += "}}";
    if (json.size() >= capacity) return false;
    memcpy(out, json.c_str(), json.size() + 1);
    return true;
}
bool watch(char* out, std::uint32_t capacity) {
    ++watches;
    cheeky::performance_card::Numbers n;
    n.game_fps = 45.2; n.headset_fps = 89.9; n.frame_ms = 22.1; n.low_fps = 41; n.budget_ms = 22.2; n.missed = 1.4; n.cpu_ms = 8.3;
    n.load.cpu_valid = n.load.gpu_valid = true;
    n.load.cpu_total = 31; n.load.cpu_busiest_core = 78; n.load.gpu_busy = 92; n.load.gpu_3d = 88; n.load.gpu_compute = 41; n.load.gpu_flow = 22; n.load.gpu_copy = 3;
    n.load.vram_used = 9ull << 30; n.load.vram_total_used = 12ull << 30; n.load.vram_capacity = 16ull << 30;
    n.dlss5 = Dlss5RunState::running; n.frame_gen = cheeky::performance_card::RunState::running;
    n.passes = {{L"GAME RENDER", 9.8}, {L"DLSS-SR", 3.1, 2.0, 1.1, 0, true}, {L"FRAME GEN", 2.4, 1.2, .8, 0, true}, {L"DLSS 5", 4.0, 4.0, 0, 0, false, true}};
    for (int i = 0; i < 160; ++i) n.frames.push_back(21.5F + (i % 37 == 0 ? 14.F : i % 5 * .4F));
    const auto before = extra;
    extra += ",\"performance_overlay\":" + cheeky::performance_card::to_json(n);
    const bool done = snapshot(out, capacity);
    extra = before;
    return done;
}

struct Stage {
    static constexpr int width = 1600, height = 900;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> target, readable;
    ComPtr<ID3D11RenderTargetView> view;
    InputState input;
    Menu menu;
    bool open{true};
    std::filesystem::path folder;
    double spent{}; // Milliseconds over `drawn` frames.
    unsigned drawn{};
    OverlayRuntime runtime{1, command, snapshot, "OpenXR layer", watch};

    Stage() {
        require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)), "WARP is unavailable");
        D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
        require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &target)) && SUCCEEDED(device->CreateRenderTargetView(target.Get(), nullptr, &view)), "No render target");
        desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &readable)), "No readable texture");
        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {width, height};
        io.DeltaTime = 1 / 60.F;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        require(ImGui_ImplDX11_Init(device.Get(), context.Get()), "The ImGui renderer did not start");
        input.config_path = std::filesystem::temp_directory_path() / (L"cheeky-menu-test-" + std::to_wstring(GetCurrentProcessId()) + L".ini");
        DeleteFileW(input.config_path.c_str());
    }
    ~Stage() { ImGui_ImplDX11_Shutdown(); ImGui::DestroyContext(); DeleteFileW(input.config_path.c_str()); }
    void frame(int count = 1) {
        for (; count > 0; --count) {
            const float behind[]{.10F, .16F, .22F, 1};
            context->ClearRenderTargetView(view.Get(), behind);
            ImGui_ImplDX11_NewFrame();
            ImGui::NewFrame();
            LARGE_INTEGER from{}, to{}, second{};
            QueryPerformanceCounter(&from);
            menu.draw(runtime, input, "D3D12", open);
            QueryPerformanceCounter(&to); QueryPerformanceFrequency(&second);
            spent += 1000. * (to.QuadPart - from.QuadPart) / second.QuadPart; ++drawn;
            ImGui::Render();
            context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
    }
    ImVec2 find(const char* id) {
        float x{}, y{};
        if (!menu.find(id, x, y)) throw std::runtime_error(std::string("Not on the page: ") + id);
        return {x, y};
    }
    void move(ImVec2 to) { ImGui::GetIO().AddMousePosEvent(to.x, to.y); frame(2); }
    void hold(bool down) { ImGui::GetIO().AddMouseButtonEvent(0, down); frame(2); }
    ImVec2 bring(const char* id) { // Scrolls it into view.
        ImGui::GetIO().AddMousePosEvent(width / 2, height / 2);
        for (int i = 0; i < 30 && find(id).y > height - 120; ++i) { ImGui::GetIO().AddMouseWheelEvent(0, -1); frame(2); }
        return find(id);
    }
    void click(const char* id) { move(bring(id)); hold(true); hold(false); }
    void key(ImGuiKey key) { ImGui::GetIO().AddKeyEvent(key, true); frame(); ImGui::GetIO().AddKeyEvent(key, false); frame(); }
    void settle() { Sleep(260); frame(2); } // Until the next snapshot.
    void picture(const char* name) {
        if (folder.empty()) return;
        ImGui::GetIO().AddMousePosEvent(-100, -100);
        frame(3);
        context->CopyResource(readable.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE pixels{};
        require(SUCCEEDED(context->Map(readable.Get(), 0, D3D11_MAP_READ, 0, &pixels)), "No pixels");
        std::ofstream out(folder / (std::string(name) + ".bmp"), std::ios::binary);
        const BITMAPINFOHEADER info{sizeof(info), width, -height, 1, 32, BI_RGB};
        const BITMAPFILEHEADER file{0x4D42, sizeof(file) + sizeof(info) + width * height * 4, 0, 0, sizeof(file) + sizeof(info)};
        out.write(reinterpret_cast<const char*>(&file), sizeof(file)).write(reinterpret_cast<const char*>(&info), sizeof(info));
        for (int y = 0; y < height; ++y) out.write(static_cast<const char*>(pixels.pData) + y * pixels.RowPitch, width * 4);
        context->Unmap(readable.Get(), 0);
    }
};
}

int run_menu_tests(const char* pictures) {
    try {
        Stage s;
        if (pictures) { s.folder = pictures; std::filesystem::create_directories(s.folder); }
        settings.nr_enabled = settings.fg.enabled = true;
        settings.eye_marker_calibration = true;
        cheeky::foveated_dlss::update_settings(settings); settings = cheeky::foveated_dlss::configured_settings();
        s.frame(3);
        s.picture("overview");

        s.click("section-FgEnabled");
        require(!settings.fg.enabled && last_command == "set\nFgEnabled=0\n", "A switch did not reach the runtime");
        s.click("section-FgEnabled");
        require(settings.fg.enabled, "The switch did not turn back on");

        require(!watches, "The performance numbers were asked for too early");
        measured = true;
        s.click("tab-1");
        s.settle();
        require(watches > 0, "Upscaling did not ask for the performance numbers");
        s.picture("upscaling");
        // A slider is sent once, when it is let go.
        const auto width = settings.width;
        const auto knob = s.bring("Width");
        s.move(knob); const auto before = commands;
        s.hold(true);
        s.move({knob.x - 40, knob.y}); s.move({knob.x - 70, knob.y});
        require(commands == before && settings.width == width, "A moving slider was sent already");
        s.hold(false);
        require(commands == before + 1 && settings.width < width, "The slider's value was not sent once");
        // With the keyboard.
        const auto typed = settings.width;
        s.key(ImGuiKey_RightArrow);
        require(settings.width > typed, "The arrow key did not move the slider");

        s.click("tab-2"); s.settle(); s.picture("frame-gen");
        s.click("tab-3"); s.settle(); s.picture("dlss5");
        s.click("tab-4"); s.settle(); s.picture("headset");
        s.bring("calibration_recalibrate");
        s.picture("headset-calibration");
        const auto asked = watches;
        s.settle();
        require(watches == asked, "The performance numbers were asked for on a page without them");
        s.click("tab-5"); s.settle();
        require(watches > asked, "Diagnostics did not ask for the performance numbers");
        require(s.find("PerformanceOverlay").y < Stage::height / 2, "The overlay mode selector should be at the top of Diagnostics");
        s.picture("diagnostics");
        s.spent = 0; s.drawn = 0;
        s.frame(120);
        std::cout << "Diagnostics page: " << s.spent / s.drawn << " ms of CPU time a frame\n";
        s.click("report_folder");
        require(last_command == "report_folder\n", "The support ZIP was not asked for");
        s.click("details"); s.settle();
        require(GetPrivateProfileIntW(L"Overlay", L"DetailedStats", 0, s.input.config_path.c_str()) == 1, "Showing the detailed stats was not kept");
        s.picture("details");
        s.spent = 0; s.drawn = 0;
        s.frame(120);
        std::cout << "Diagnostics page with detailed stats: " << s.spent / s.drawn << " ms of CPU time a frame\n";
        for (const auto* name : {"details-2", "details-3", "details-4", "details-5"}) {
            ImGui::GetIO().AddMousePosEvent(Stage::width / 2, Stage::height / 2);
            for (int i = 0; i < 6; ++i) { ImGui::GetIO().AddMouseWheelEvent(0, -1); s.frame(2); }
            s.picture(name);
        }
        for (int i = 0; i < 60; ++i) { ImGui::GetIO().AddMousePosEvent(Stage::width / 2, Stage::height / 2); ImGui::GetIO().AddMouseWheelEvent(0, 1); s.frame(2); }
        s.click("details");
        s.click("tab-0"); s.settle();

        // The menu's own choices.
        s.click("menu-key");
        require(s.input.rebinding, "Changing the menu key did not start");
        s.input.rebinding = false; s.input.rebound_key = VK_F7; s.frame(2);
        require(s.input.menu_key == VK_F7, "The new menu key was not taken");
        s.picture("new-key");
        s.click("menu-key-usual");
        require(s.input.menu_key == VK_F8, "The menu key did not go back to F8");
        s.click("menu-pointer");
        require(!s.input.headset_pointer, "VR controllers were not turned off");
        s.click("menu-pointer");
        s.click("menu-size-50");
        s.frame(2);
        s.picture("size-50");
        s.click("menu-size-150");
        s.frame(2); s.open = true;
        s.picture("size-150");
        s.click("menu-size-100");

        running_dlss = false;
        s.settle();
        s.picture("no-dlss");
        const auto shows = [&](const char* id) { float x{}, y{}; return s.menu.find(id, x, y); };
        s.click("tab-4"); s.settle();
        require(!shows("calibration_recalibrate"), "Eye calibration is offered in a game without DLSS");
        running_dlss = true; s.settle();
        require(shows("calibration_recalibrate"), "Eye calibration is missing in a game with DLSS");
        extra = ",\"quad_views\":{\"active\":true}"; s.settle();
        require(!shows("calibration_recalibrate"), "Eye calibration is offered in quad views");
        extra.clear();
        s.click("close");
        require(!s.open, "The close button did not close the menu");
        std::cout << "Menu PASS\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << "FAIL: " << error.what() << '\n'; return 1; }
}
