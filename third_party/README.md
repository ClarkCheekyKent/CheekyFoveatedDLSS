# Third-party dependencies

This directory contains minimal, pinned source snapshots used by Cheeky.

| Dependency | Pinned version | Files retained | Upstream |
| --- | --- | --- | --- |
| Dear ImGui | 1.92.5, commit `3912b3d9a9c1b3f17431aebafd86d2f40ee6e59c` | Core sources, headers, Win32 and DX11/DX12 backends | https://github.com/ocornut/imgui |
| MinHook | commit `8fda4f5481fed5797dc2651cd91e238e9b3928c6` | Public header and x64 implementation | https://github.com/TsudaKageyu/minhook |
| OpenXR SDK | 1.1.61, tag `release-1.1.61` | Core, platform, and API-layer negotiation headers | https://github.com/KhronosGroup/OpenXR-SDK |
| OpenVR SDK | 2.15.6, commit `0924064316de3effbcd1acf1e309182a2deb1c05` | Public `openvr.h`; no runtime DLL replacement | https://github.com/ValveSoftware/openvr |
| UEVR | API 2.39.0, commit `4ee5c6b6162dee2291fc75f9dfc57667f6d45a2d` | Public C `API.h` only (separately MIT licensed) | https://github.com/praydog/UEVR |
| NVIDIA Optical Flow | API 5.0 | Common, D3D11 and D3D12 interface headers; MIT notices retained | https://developer.nvidia.com/optical-flow-sdk |

Upstream license files are retained beside each dependency.
The UEVR header also retains its complete MIT notice. The UEVR runtime uses
MinHook and OpenVR headers.

Dependency updates should be deliberate and followed by both Debug and Release builds; the normal build does not download or update third-party code.

The standalone host compiles its own copy of Dear ImGui. Its DX11/DX12 backend
files carry a small local pixel-shader adaptation in backends/cheeky_overlay_color.h:
sRGB UI colors are converted to scRGB or Rec.2020/PQ at a 203-nit white, or to
linear values for sRGB render targets. Shader alpha blending uses the presentation
target's color space (PQ blending is an approximation). All other retained ImGui
sources match the pinned commit above apart from whitespace cleanup.
