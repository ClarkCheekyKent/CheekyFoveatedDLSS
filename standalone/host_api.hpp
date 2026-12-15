#pragma once
#include <Windows.h>
#include <cstdint>

// Start once, outside DllMain. Host values match CheekyRuntimeHost.
using CheekyHostStartFn = bool (*)(std::uint32_t);
// Same, but keeps the log, settings and reports in config_directory (created if
// missing) instead of the host DLL's folder.
using CheekyHostStartWithConfigFn = bool (*)(std::uint32_t, const wchar_t*);
// OpenXR layer host only. Renderer 0 is D3D11 and 1 is D3D12, as in Tick. A null
// device means the session ended.
using CheekyHostOpenXRGraphicsFn = void (*)(std::uint32_t, void*, void*);
using CheekyHostSnapshotFn = bool (*)(char*, std::uint32_t);
