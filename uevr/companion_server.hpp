#pragma once
// Serves the command pipe in shared/companion.hpp from the resident runtime.
// One thread and one connection at a time; it lives until the game exits.
#include "../shared/companion.hpp"
#include <sddl.h>

namespace cheeky::companion {
using RequestHandler = std::string (*)(const std::string&);
using ServerLog = void (*)(const char*, ...);

// Full access for the game's own user and nobody else.
inline std::wstring user_only_access() {
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value)) return {};
    alignas(TOKEN_USER) std::array<BYTE, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
    DWORD bytes{};
    LPWSTR sid{};
    if (!GetTokenInformation(token.value, TokenUser, user.data(), static_cast<DWORD>(user.size()), &bytes) ||
        !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid)) return {};
    std::wstring access = std::wstring(L"D:P(A;;GA;;;") + sid + L")";
    LocalFree(sid);
    return access;
}

struct Server {
    RequestHandler handle{};
    ServerLog log{};
    std::filesystem::path executable, config;
    bool uevr{};

    void run() {
        const auto access = user_only_access();
        PSECURITY_DESCRIPTOR descriptor{};
        if (access.empty() || !ConvertStringSecurityDescriptorToSecurityDescriptorW(access.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) {
            log("COMPANION unavailable: access control error=%lu", GetLastError());
            return;
        }
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
        // First instance: never join a pipe that another process created.
        const Handle pipe(CreateNamedPipeW(pipe_name(GetCurrentProcessId()).c_str(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 65536, pipe_request_capacity, 0, &attributes));
        const auto error = GetLastError();
        LocalFree(descriptor);
        const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!pipe || !event) { log("COMPANION unavailable: pipe error=%lu", error); return; }
        log("COMPANION ready published=%u", publish_running_game(executable, config, uevr) ? 1U : 0U);
        for (;;) {
            OVERLAPPED io{}; io.hEvent = event.value;
            DWORD bytes{};
            const auto connected = ConnectNamedPipe(pipe.value, &io);
            const auto connect_error = connected || GetLastError() == ERROR_PIPE_CONNECTED ? ERROR_SUCCESS
                : finish_io(pipe.value, io, FALSE, INFINITE, bytes);
            if (connect_error == ERROR_SUCCESS) {
                std::string request;
                while (read_message(pipe.value, event.value, request, pipe_request_capacity, pipe_idle_ms) == ERROR_SUCCESS)
                    if (write_message(pipe.value, event.value, handle(request), pipe_idle_ms) != ERROR_SUCCESS) break;
            } else if (connect_error != ERROR_NO_DATA) Sleep(100);
            DisconnectNamedPipe(pipe.value);
        }
    }
};

inline bool start_server(Server server) {
    const auto context = new Server(std::move(server));
    const Handle thread(CreateThread(nullptr, 0, [](void* raw) -> DWORD {
        auto* const running = static_cast<Server*>(raw);
        try { running->run(); } catch (...) { running->log("COMPANION stopped by an exception"); }
        delete running;
        return 0;
    }, context, 0, nullptr));
    if (!thread) delete context;
    return bool(thread);
}
}
