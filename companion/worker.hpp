#pragma once
// Talks to games away from the window's thread, so a busy game never freezes
// the app. Edits are merged by key and sent before the next status read.
#include "launch.hpp"
#include "nvidia_files.hpp"
#include "snapshot.hpp"
#include "uevr_scan.hpp"
#include "vulkan_profile.hpp"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <set>
#include <thread>

namespace cheeky::companion {
struct FoundFile { std::filesystem::path path; FileVersion version{}; }; // Empty: none.
struct Update {
    std::vector<Game> games;
    std::wstring executable; // The game that status, values and message describe.
    Status status;
    Values values;
    std::string message; // Why something failed.
    bool failed{};
    VulkanProfile vulkan_profile{VulkanProfile::ready};
    std::array<FoundFile, nvidia_file_count> files; // NVIDIA's, for that game. For frame generation only the shared one.
    std::uint64_t edits{}; // Edits included in values.
    std::vector<std::pair<std::wstring, std::wstring>> replaced; // Launchers, and the games that took their place.
};

class Worker {
public:
    Worker(HWND window, UINT message) : window_(window), message_(message), thread_([this] { run(); }) {}
    ~Worker() {
        { std::lock_guard lock(mutex_); stopping_ = true; }
        wake_.notify_all();
        thread_.join();
    }
    void select(const std::wstring& executable) { { std::lock_guard lock(mutex_); selected_ = executable; refresh_ = true; } wake_.notify_all(); }
    void refresh() { { std::lock_guard lock(mutex_); refresh_ = true; } wake_.notify_all(); }
    // Also asks a running game for the performance overlay's numbers.
    void watch(bool on) { if (watching_.exchange(on) != on) refresh(); }
    // Returns the edit's number; values in an Update with a lower one are older.
    std::uint64_t edit(const std::wstring& executable, const std::string& key, const std::string& value) {
        std::uint64_t number{};
        { std::lock_guard lock(mutex_); pending_[executable][key] = value; number = ++edits_; }
        wake_.notify_all();
        return number;
    }
    // Sent after the edits made before it. Numbered like an edit.
    std::uint64_t command(const std::wstring& executable, const std::string& name, const std::string& payload = {}) {
        std::uint64_t number{};
        { std::lock_guard lock(mutex_); commands_.push_back({executable, name, payload}); number = ++edits_; }
        wake_.notify_all();
        return number;
    }
    bool take(Update& update) {
        std::lock_guard lock(mutex_);
        if (!ready_) return false;
        update = std::move(update_); update_ = {}; ready_ = false;
        return true;
    }

private:
    struct Command { std::wstring executable; std::string name, payload; };
    void run() {
        auto kept = startup_kept_games();
        std::set<std::filesystem::path> seen;                                // Checked for being a launcher.
        std::vector<std::pair<std::wstring, std::wstring>> replaced;         // By this run of the app.
        std::wstring last_selected;
        std::map<std::wstring, std::string> refused; // Shown until the next edit of that game works.
        for (;;) {
            std::map<std::wstring, std::map<std::string, std::string>> pending;
            std::vector<Command> commands;
            Update next;
            {
                std::unique_lock lock(mutex_);
                wake_.wait_for(lock, std::chrono::seconds(1), [this] { return stopping_ || refresh_ || !pending_.empty() || !commands_.empty(); });
                if (stopping_ && pending_.empty() && commands_.empty()) return; // The last edit is never lost.
                refresh_ = false;
                pending.swap(pending_);
                commands.swap(commands_);
                next.executable = selected_;
                next.edits = edits_;
            }
            try {
                for (const auto& [executable, changes] : pending) {
                    std::string text, message;
                    for (const auto& [key, value] : changes) text += key + '=' + value + '\n';
                    if (change_settings(executable, text, message)) refused.erase(executable);
                    else refused[executable] = message;
                }
                for (const auto& [executable, name, payload] : commands) {
                    std::string message;
                    if (send_command(executable, name, payload, message)) refused.erase(executable);
                    else refused[executable] = message;
                }
                if (next.executable != last_selected) {
                    last_selected = next.executable;
                    if (pending_selection(last_selected)) {
                        const auto record = store_game_for(last_selected);
                        if (record && record->program.empty()) {
                            const auto profiles = scan_uevr(uevr_root());
                            if (const auto* profile = find_store_uevr(*record, profiles))
                                bind_store_game(profile->program, {}, profile->profile);
                        }
                    }
                }
                next.games = list_games(kept);
                // Cheeky runs in the game, not in its launcher. After the edits, so none is lost.
                for (const auto& game : next.games) {
                    if (!seen.insert(game.path).second) continue;
                    const auto program = replacement(game);
                    if (program.empty()) continue;
                    const auto name = lower(program.filename().wstring());
                    if (const auto problem = replace_launcher(game.path, program); !problem.empty()) { refused[game.executable] = problem; continue; }
                    std::erase(kept, game.executable);
                    kept.push_back(name);
                    replaced.emplace_back(game.executable, name);
                }
                if (const auto count = next.replaced.size(); count != replaced.size()) { next.replaced = replaced; next.games = list_games(kept); }
                next.vulkan_profile = sync_vulkan_profile();
                kept.clear();
                for (const auto& game : next.games) kept.push_back(game.executable);
                const auto selected = std::find_if(next.games.begin(), next.games.end(), [&](const Game& game) { return game.executable == next.executable; });
                if (selected != next.games.end()) {
                    next.files[dlss5_file].path = find_nr(shared_directory(), layer_directory(), selected->path, selected->native_vr);
                    std::error_code missing;
                    if (const auto file = shared_directory() / fg_file; std::filesystem::is_regular_file(file, missing)) next.files[frame_gen_file].path = file;
                    for (auto& file : next.files) if (!file.path.empty()) file.version = file_version(file.path);
                }
                load(next, watching_);
                if (const auto found = refused.find(next.executable); found != refused.end() && !next.failed) { next.failed = true; next.message = found->second; }
            } catch (const std::exception& error) { next.failed = true; next.message = error.what(); }
            {
                std::lock_guard lock(mutex_);
                update_ = std::move(next); ready_ = true;
            }
            PostMessageW(window_, message_, 0, 0);
        }
    }
    static void load(Update& next, bool watching) {
        for (const auto& game : next.games) {
            if (game.executable != next.executable) continue;
            std::string text;
            if (game.pid && send_request(game.pid, watching ? "watch" : "snapshot", text)) {
                next.status = read_status(text, watching);
                next.values = next.status.settings;
                return;
            }
            next.status.running = game.pid != 0;
            if (game.pid) { next.failed = true; next.message = text; }
        }
        Settings settings;
        std::string error;
        if (next.executable.empty()) return;
        if (load_settings(next.executable, settings, error)) next.values = settings_values(settings);
        else { next.failed = true; next.message = error; }
    }

    HWND window_{};
    UINT message_{};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::map<std::wstring, std::map<std::string, std::string>> pending_;
    std::vector<Command> commands_;
    std::wstring selected_;
    Update update_;
    std::uint64_t edits_{};
    bool ready_{}, refresh_{true}, stopping_{};
    std::atomic<bool> watching_{};
    std::thread thread_; // Last: it uses everything above.
};
}
