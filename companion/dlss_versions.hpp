#pragma once
// Which DLSS versions a game uses, for its card on the overview.
#include "inspect.hpp"
#include "nvidia_files.hpp"
#include "snapshot.hpp"

namespace cheeky::companion {
inline constexpr FileVersion newest_dlss{310, 9, 16, 0}; // That Cheeky knows of.
inline constexpr wchar_t dlss_swapper[] = L"https://github.com/beeradmoore/dlss-swapper";
struct DlssLine {
    const wchar_t* name;
    std::wstring text;
    bool old{}; // And the user can replace it in the game's folder.
};
// In VR only Cheeky's frame generation runs, so the game's own file matters only
// while the shared one is not there.
inline bool offers_frame_gen(const DlssFiles& found, bool uses_dlss, bool shared) {
    return uses_dlss && !shared && (found.files[2].empty() || (found.versions[2] != FileVersion{} && found.versions[2] < nvidia_files[frame_gen_file].version));
}
enum class DlssCopy { game, nvidia, cheeky };
inline DlssCopy copy_of(const std::filesystem::path& file) {
    const auto plain = [](const std::filesystem::path& name) { return lower(name.lexically_normal().make_preferred().wstring()); };
    const auto path = plain(file), shared = plain(shared_directory());
    if (!shared.empty() && path.starts_with(shared + L'\\')) return DlssCopy::cheeky;
    return path.find(L"\\ngx\\models\\") != path.npos ? DlssCopy::nvidia : DlssCopy::game;
}
// While the game runs, what it has loaded; otherwise what is in its folder. The
// frame generation line is about the file that Cheeky's own uses; `shared` is
// the version of the downloaded one.
inline std::vector<DlssLine> dlss_lines(const Status& status, const DlssFiles& found, bool uses_dlss, const std::optional<FileVersion>& shared) {
    const auto named = [](const FileVersion& version) { return version == FileVersion{} ? std::wstring(L"Unknown version") : version_name(version); };
    const bool live = status.reachable && status.lists_dlss;
    std::vector<DlssLine> lines;
    for (const int kind : {0, 1}) {
        DlssLine line{kind ? L"Ray Reconstruction" : L"Super Resolution"};
        FileVersion best{}; // With several copies loaded, NVIDIA's code picks the newest.
        bool from_game{};
        for (const auto& file : status.dlss_files) {
            if (!live || file.kind != kind) continue;
            const bool game = copy_of(file.path) == DlssCopy::game;
            const auto text = named(file.version) + (game ? L", the game's copy" : L", NVIDIA's shared copy");
            if (line.text.find(text) == line.text.npos) line.text += (line.text.empty() ? L"" : L"\n") + text;
            best = std::max(best, file.version);
            from_game |= game;
        }
        if (line.text.empty() && !found.files[kind].empty()) {
            line.text = named(found.versions[kind]) + (live ? L", not loaded" : L"");
            if (!live) { best = found.versions[kind]; from_game = true; }
        }
        line.old = from_game && best != FileVersion{} && best < newest_dlss;
        if (line.old) line.text += L" (old)";
        if (!line.text.empty()) lines.push_back(std::move(line));
    }
    const auto& wanted = nvidia_files[frame_gen_file].version;
    const LoadedDlss* loaded{}; // Cheeky's copy, or else the newest.
    const auto rank = [](const LoadedDlss& file) { return std::pair(copy_of(file.path) == DlssCopy::cheeky, file.version); };
    if (live) for (const auto& file : status.dlss_files) if (file.kind == 2 && (!loaded || rank(*loaded) < rank(file))) loaded = &file;
    std::wstring text;
    const auto with_copy = [&](const FileVersion& version, DlssCopy copy) {
        return named(version) + (copy == DlssCopy::cheeky ? L", Cheeky's copy" : copy == DlssCopy::nvidia ? L", NVIDIA's shared copy" : version != FileVersion{} && version < wanted ? L", older than Cheeky's" : L", the game's copy");
    };
    if (loaded) text = with_copy(loaded->version, copy_of(loaded->path));
    else if (shared) text = with_copy(*shared, DlssCopy::cheeky);
    else if (!found.files[2].empty()) text = with_copy(found.versions[2], DlssCopy::game);
    else if (uses_dlss) text = L"None in this game";
    if (live && !loaded && (shared || !found.files[2].empty())) text += L", not loaded";
    if (uses_dlss && !text.empty()) lines.push_back({L"Frame Gen", text});
    return lines;
}
}
