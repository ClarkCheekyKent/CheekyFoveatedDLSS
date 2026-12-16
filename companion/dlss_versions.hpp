#pragma once
// Which DLSS versions a game uses, for its card on the overview.
#include "inspect.hpp"
#include "snapshot.hpp"

namespace cheeky::companion {
inline constexpr FileVersion newest_dlss{310, 9, 16, 0}; // That Cheeky knows of.
inline constexpr wchar_t dlss_swapper[] = L"https://github.com/beeradmoore/dlss-swapper";
struct DlssLine {
    const wchar_t* name;
    std::wstring text;
    bool old{}; // And the user can replace it in the game's folder.
};
enum class DlssCopy { game, nvidia, cheeky };
inline DlssCopy copy_of(const std::filesystem::path& file) {
    const auto plain = [](const std::filesystem::path& name) { return lower(name.lexically_normal().make_preferred().wstring()); };
    const auto path = plain(file), shared = plain(shared_directory());
    if (!shared.empty() && path.starts_with(shared + L'\\')) return DlssCopy::cheeky;
    return path.find(L"\\ngx\\models\\") != path.npos ? DlssCopy::nvidia : DlssCopy::game;
}
// While the game runs, what it has loaded; otherwise what is in its folder.
inline std::vector<DlssLine> dlss_lines(const Status& status, const DlssFiles& found) {
    constexpr const wchar_t* names[]{L"Super Resolution", L"Ray Reconstruction", L"Frame Gen"};
    const auto named = [](const FileVersion& version) { return version == FileVersion{} ? std::wstring(L"Unknown version") : version_name(version); };
    const bool live = status.reachable && status.lists_dlss;
    std::vector<DlssLine> lines;
    for (int kind = 0; kind < 3; ++kind) {
        DlssLine line{names[kind]};
        FileVersion best{}; // With several copies loaded, NVIDIA's code picks the newest.
        bool from_game{};
        for (const auto& file : status.dlss_files) {
            if (!live || file.kind != kind) continue;
            const auto copy = copy_of(file.path);
            const auto text = named(file.version) + (copy == DlssCopy::cheeky ? L", Cheeky's copy" : copy == DlssCopy::nvidia ? L", NVIDIA's shared copy" : L", the game's copy");
            if (line.text.find(text) == line.text.npos) line.text += (line.text.empty() ? L"" : L"\n") + text;
            best = std::max(best, file.version);
            from_game |= copy == DlssCopy::game;
        }
        if (const auto& file = found.files[kind]; line.text.empty() && !file.empty()) {
            const auto version = file_version(file);
            line.text = named(version) + (live ? L", not loaded" : L"");
            if (!live) { best = version; from_game = true; }
        }
        line.old = from_game && best != FileVersion{} && best < newest_dlss;
        if (!line.text.empty()) lines.push_back(std::move(line));
    }
    return lines;
}
}
