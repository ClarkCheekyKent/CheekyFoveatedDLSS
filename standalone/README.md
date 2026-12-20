# Cheeky Companion and the game runtime

Run `CheekyCompanionSetup.exe` and use **Cheeky Companion** for game setup. It
installs the shared runtime for OpenXR, the Native VR Proxy and UEVR. See the
[installation guide](../README.md#installation) for the route for your game.

### OpenXR games without a game-folder loader (experimental)

In a D3D11 or D3D12 OpenXR game, the installed OpenXR layer can start Cheeky by
itself, with no files in the game folder. It is off for every game until you
turn that game on in **Cheeky Companion** from the Start menu, or by its executable name:

```powershell
powershell -ExecutionPolicy Bypass -File "C:\Program Files\CheekyFoveatedDLSS\OpenXR\cheeky-openxr-game.ps1" -Exe Game.exe
```

Add `-Disable` to turn it off again. Restart the game after either change.

- **Use one Cheeky per game.** Do not enable a game here if it has a Cheeky
  game-folder loader or the Cheeky UEVR plugin. The layer does nothing when it finds another Cheeky already loaded, but
  one that loads later, as the UEVR plugin does, is refused.
- Settings, logs and support ZIPs are kept per game in
  `%LOCALAPPDATA%\CheekyFoveatedDLSS\<executable name without .exe>`.
- Frame generation and Universal DLSS 5 also start in games that show no desktop
  window. The F8 menu still needs a desktop window, including in the headset.
- For DLSS-NR, the copy of `nvngx_dlssnr.dll` that Cheeky Companion downloads serves
  every game. Without it, Cheeky looks beside its runtime DLL, then in
  `C:\Program Files\CheekyFoveatedDLSS\OpenXR`, then beside the game executable.
- The `LAYER-HOST` line in `%TEMP%\CheekyOpenXR-*.log` says whether it started and why not.

The setting is the DWORD value `<executable name>` = 1 under
`HKCU\Software\CheekyFoveatedDLSS\OpenXR\Games`. The same key under `HKLM` enables
a game for all users; a value in `HKCU` takes priority. The DWORD value `LayerOff` = 1
under `HKCU\Software\CheekyFoveatedDLSS\OpenXR` turns the layer off in every game of
that user. `cheeky-ctl layer off` also turns it off in Windows if run as administrator.

#### Cheeky Companion

The desktop app lists games that are on, running, or have saved settings. Use
**Add a game** to choose another game's program file.

- **Settings** change a running game at once. Otherwise they are saved for its
  next launch. The F8 menu in the game has the same pages.
- **Download** on the DLSS 5 tab gets `nvngx_dlssnr.dll` from NVIDIA's package and
  keeps it, with NVIDIA's license, in `%LOCALAPPDATA%\CheekyFoveatedDLSS\NGX` for
  every game. Only the one expected file is accepted, by its SHA-256.
- For a DLSS game whose folder has an older or no `nvngx_dlssg.dll`, the overview and the
  **Frame Gen** tab offer the same for that file, from NVIDIA's DLSS repository. Cheeky's DLSS-G frame
  generation looks for it there first, then beside the game executable.
- The cross on a game in the list, a right-click or the Delete key removes the game:
  Cheeky is turned off for it, and its settings stay for when it is added again.
- Games that Cheeky's UEVR plugin runs in appear after their first start. See
  [Games with UEVR](../USAGE.md#games-with-uevr).
- The **Native VR Proxy** installed through Companion uses the same live
  controls and per-user settings as the OpenXR setup.

#### Control from another program

A game started this way, or by the UEVR plugin, can be controlled by other programs of the same Windows
user. `cheeky-ctl.exe`, built to `bin\Release`, is the command-line example:

```powershell
cheeky-ctl list
cheeky-ctl enable Game.exe
cheeky-ctl layer off
cheeky-ctl launch "C:\Games\Game.exe"
cheeky-ctl set Game.exe Width=0.5 FgEnabled=true
cheeky-ctl snapshot Game.exe
```

`set` changes a running game at once. For a closed game it edits that game's
`CheekyFoveatedDLSS.ini`, which is read at the next launch. Setting names are the
ones in that file. If the game runs as administrator, run the tool as
administrator too.

`shared/companion.hpp` documents the interface: running games are listed under
`HKCU\Software\CheekyFoveatedDLSS\OpenXR\Running`, and each serves
`\\.\pipe\CheekyFoveatedDLSS-<pid>`, which only the same user on the same PC can
open. Other Cheeky hosts have no pipe.

### DXGI forwarding

On the first DXGI call, Cheeky loads `dxgi2.dll` from its own directory and
forwards the three factory exports, `DXGIGetDebugInterface1`, and
`DXGIDeclareAdapterRemovalSupport` through it. Missing exports and all other
exports use Windows DXGI directly: some mods expose unusable private-export
stubs when renamed. If the file is absent or cannot load, Cheeky continues using Windows DXGI.
`CheekyFoveatedDLSS-Loader.log` beside `dxgi.dll` records the result and Windows
error code (also sent to debug output). Restart after changing either DLL.

This is a loading mechanism, not a guarantee of compatibility with another mod.
The second mod must tolerate renaming. Factory creation, debug-interface and
adapter-removal-support calls that reenter Cheeky through another mod's hook
bypass the chain and use Windows DXGI. If that path also loops back, Cheeky
returns `DXGI_ERROR_INVALID_CALL` instead of overflowing the stack. This guard
covers VRPerfKit's five hooked DXGI exports. Luke Ross/R.E.A.L. VR compatibility
still requires testing in the specific game.

## Settings and diagnostics

Press **F8** by default to open or close Cheeky's menu. Its pages are those of the
Companion app: Overview, Upscaling, Frame Gen, DLSS 5, Headset and Diagnostics.
Changes are saved automatically. **This menu**, on the Overview page, changes the menu
key and the size of the menu. The key is saved in the game's `CheekyOverlay.ini`
under `%LOCALAPPDATA%\CheekyFoveatedDLSS`. **Use F8** restores the default.
Pause the game when changing settings if it continues to react to keys while
the menu is open; some games poll input outside Windows message handling.
An open menu stays visible when the game loses desktop focus, as long as the
game continues presenting frames. Desktop keyboard/mouse capture and the menu
hotkey apply only while the game has focus; switching apps releases the cursor.

Each game has its own `CheekyFoveatedDLSS.ini` under
`%LOCALAPPDATA%\CheekyFoveatedDLSS\<game name>`. That folder also holds runtime
logs and support reports.

Permanent startup diagnostics are written to `CheekyFoveatedDLSS-Host.log` and
`CheekyFoveatedDLSS-Standalone.log` in
that directory. They identify each launch, thread, loader and component build
(including the matching PDB identifier when available), then record startup operations with begin/end markers, return
codes and elapsed milliseconds. A begin without an end identifies an operation
that did not return; `interrupted` identifies a scope that exited without normal
completion. First game presentation, overlay initialization and receipt of the
configured menu hotkey are recorded once per process. These diagnostics require
no switch and add no continuous frame/input trace or automatic memory dumps.
Include both logs when the menu never opens.

The overlay exposes the shared settings, including D3D11 direct/transport, center
and peripheral SR, full/foveated NR before or after upscaling, gaze, calibration,
presets and diagnostics. D3D11 NR uses the existing D3D12 transport path.
The overlay renders SDR, scRGB and HDR10 with the game's presentation color
space; HDR10 alpha blending is approximate.

The **DLSS-SR** tab compares SR on/off FPS, FPS gain (including percent), and
frame-time change from presentation cadence. Sample both modes for about two
seconds each in the same scene. Each mode retains its last sample. SR and NR
GPU timings, resolutions, and crop pixel percentages live in their respective tabs.

DLSS-NR is experimental and off by default. Its compatible NVIDIA and Streamline
runtimes are supplied separately. Download `nvngx_dlssnr.dll` in Cheeky Companion, or put it
beside the nested `CheekyFoveatedDLSSRuntime.dll` or the game executable; keep Streamline components in
the locations expected by the game. D3D11 requires **DX12 Transport** for NR.
See the [NR settings reference](https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS/blob/master/USAGE.md#experimental-dlss-nr-support)
for tuning and runtime compatibility notes.

Select `D3D11D3D12Transport` manually in the **DLSS-NR** tab.
The NR toggle and hotkey do not change the transport setting.
The private DX12 path explicitly registers the loaded DLSS library's directory
when the game's NGX initialization paths are unavailable. A log entry such as
`D3D12 canonical create ... result=0xBAD0000B` means that private DLSS feature
creation failed before after-upscaling NR could run; it is not evidence of a
missing NR DLL. Include the nested runtime log when reporting this failure.

The resident runtime enforces one active Cheeky host per process. Set up each
game through the OpenXR layer, the Native VR Proxy, or UEVR. Restart the game
after changing its setup. The loader, host and runtime stay resident until game exit.

For native OpenVR/SteamVR games using D3D11 or D3D12, the F8 menu also appears
as a floating panel in the headset, including the mouse cursor. Point a VR
controller at it to use SteamVR's laser pointer, click/drag and scroll controls.
The stage has a gentle curve and stays anchored in the room. Wide canvases use
up to 120 degrees of curvature; larger canvases scale down to fit.
Drag the empty part of the top bar
with either input to move the same window in both views; resize from its border
or corner. The desktop canvas is placed in front of you on first opening, with
the same left/right window placement as the desktop. Closing and reopening
preserves its position; moving or resizing the menu does not recenter the canvas.
Point away from the UI surface to use the desktop mouse again. F8 still opens the menu in this preview;
the close button works with either input. This headset panel needs testing
in real games. Gaze and simulated gaze remain active while Cheeky's own menu
captures controller input, provided scene frames and gaze samples remain valid;
the SteamVR dashboard still blocks that exception. OpenXR gaze and calibration
use the installed Cheeky OpenXR layer.
UEVR-specific AFW projection and rendering-mode callbacks remain available
through the Cheeky UEVR plugin. Use that integration for its AFW host controls.
Native OpenVR uses the game's existing OpenVR session and the built-in adapter;
it does not require the OpenXR layer. LibOVR games, including R.E.A.L. VR with
`PreferredAPI2=1` on Pimax, likewise use the game's loaded LibOVR runtime and,
for Pimax eye tracking, its existing PVR session; see
[LibOVR games and Pimax eye tracking](../USAGE.md#libovr-games-and-pimax-eye-tracking).

## Experimental OpenXR DLSS Frame Generation

Cheeky shares its Frame Gen processing and OpenXR presenter across OpenXR games
and UEVR. Run the matching `CheekyCompanionSetup.exe`, restart the game, and use a
**OpenXR stereo** session. In F8, open **Frame Gen** and enable
**Frame generation**, which starts off. The default methods use optical flow from the eye images.
DLSS-G and other guide-based methods read the game's DLSS depth or motion vectors.

For **ACC in DX11 through OpenComposite**, default optical-flow FG runs in DX11.
Selecting DLSS-G makes FG use Cheeky's private DX12 transport while the OpenXR
session stays in DX11. Shared textures and GPU fences carry captures and generated
output between APIs. The game must have DLSS on to supply guides, which Cheeky
captures independently of the SR crop.

When FG uses game DLSS guides, the OpenXR layer matches the pair at `xrEndFrame`. Each native frame
must supply exactly two submitted eye evaluations. Missing, partial or ambiguous guide intervals retain native
presentation and recover on a later complete stereo frame. Keep **Release game
rendering** at **After all generated frames submitted** (the default) for serialized
matching. Other release modes allow experimental overlap without native frame
identity proof.

The tab includes full/foveated FG, matching the SR region and gaze placement,
manual region controls, center/peripheral scales and peripheral methods. An
**Advanced settings** section holds pacing, queue scheduling, output experiments
and diagnostics. Reset restores the FG defaults. Status, generated frame counts,
measured unique output FPS and GPU timings use the shared presenter diagnostics.
The presenter never resubmits unchanged frames. Content age is measured at
OpenXR submission, not at physical display or as GPU rendering cost.

DLSS-G requires the same NVIDIA capability as UEVR. Both eyes must be submitted
each frame. A game that supplies a different guide layout may remain on native
frames.

Vulkan OpenXR stereo supports optical-flow Frame Gen at fixed 2×, 3×, or 4×,
and **Headset image (Universal)** DLSS 5. Universal DLSS 5 runs the Vulkan
model on a focus area with optical or zero motion and flat depth. The presenter
supports single-sample color swapchains and pipelined OpenXR frame waits. During
Frame Gen, it predicts the next app frame before the current submission finishes
and reserves the corresponding runtime slot afterward. Vulkan sessions use
optical-flow alternatives for saved Frame Gen methods that need game guides.
Support ZIPs include periodic Vulkan OpenXR pacing summaries with slot counts,
prediction drift, fallbacks and runtime errors.
The Vulkan GPU and mocked OpenXR presentation checks can run without a headset
with `CheekyTests --vulkan` and `CheekyOpenXRBindingTests --vulkan-frames`.

## Loader behavior and current limits

- The DXGI loader forwards the five public entry points described above through
  optional `dxgi2.dll`; the other exports use System32 DXGI. The VERSION loader
  forwards all 17 exports to System32 VERSION and does not load `dxgi2.dll`.
  A missing Cheeky host does not disable system function forwarding.
- Cheeky host loading and graphics initialization run on a separate worker. Successful
  standalone factory creation waits up to ten seconds for this startup to
  finish before returning the factory to the game. Recursive factory creation
  by the host bypasses that wait. Failed DXGI calls retain their original error.
- VERSION startup is asynchronous.
  Temporary D3D11/D3D12 presentation-hook discovery uses WARP software devices
  to avoid initializing an extra hardware device during game startup. The
  factory hooks observe the game's actual device and swapchains independently.
  A D3D12 swap chain created before the host hooks are ready may not provide a
  usable presentation queue. If the game also loads `dxgi.dll` locally, try
  the DXGI loader so startup can finish before the factory is returned.
- Chain selection is recorded in `CheekyFoveatedDLSS-Loader.log`; other loader
  startup diagnostics are sent to the Windows debug output. If no host
  log appears, check the nested DLL layout and whether the selected loader was
  loaded at all.
- Native NGX, Streamline, multiple swap chains,
  HDR, and other injected overlays should be validated in the target game.

## Uninstall or update

Close games using Cheeky. Update from Companion or run the new
`CheekyCompanionSetup.exe`. To remove the shared installation and managed game
loaders, uninstall **Cheeky Companion** from Windows **Settings → Apps**.

## Experimental DX12 Ray Reconstruction

Native NGX RR now has separate center/periphery processing and RR preset menus
(Game default, D, E, F). SR preset selections are retained when switching modes.
RR denoises the periphery; disabling Peripheral DLSS keeps RR at input resolution
there. NR is available before and after RR. Unsupported guide contracts retain
native full-frame RR and NR. Validation across games and headsets remains limited.
