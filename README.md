# Cheeky Foveated DLSS

Reduce the cost of DLSS Super Resolution by concentrating it on the center of the image. Available for **OpenXR games**, for games played with **UEVR**, or as a **standalone integration**, for Vulkan, Direct3D 11 and Direct3D 12 games. With DLSS Performance FPS gains of 20%+ are standard, even more with eye tracked headsets which can make the foveated region even smaller.

This also supports foveating DLSS Neural Resolution (DLSS5), including running it pre-upscale and at lower resolutions (improves performance at a cost of quality).

![Diagram](assets/diagram.png)

## Requirements

- Windows 10/11, 64-bit, and an NVIDIA RTX GPU.
- A Vulkan, D3D11 or D3D12 game with DLSS Super Resolution.

## Compatibility
This should work with most games that have DLSS. Here is a non-exhaustive list of community reports whether a game is supported. 

[**Compatibility List**](https://docs.google.com/spreadsheets/d/1BY-OAfYzkDefQWvpHCd_bhzDdIYlTb6RkptmV1h70Ng/edit?usp=sharing) 

Disclaimer: If a game is not on this list or the game is marked as not-working, this does not necessarily mean it is not supported. 
These are user submitted reports and issues may be user specific. 

Please help maintain and expand this list by submitting if a game has worked for you using the [**Survey Link**](https://tally.so/r/eqVaWJ)

## Installation

Close the game and choose **one** Cheeky integration. Do not load multiple Cheeky loaders together.

### Native OpenXR

Run **CheekyOpenXRSetup.exe** and turn the game on in **Cheeky Companion**.
The installed OpenXR layer starts Cheeky in D3D11 and D3D12 games without
adding files to the game folder. SteamVR can be the OpenXR runtime for this
setup. [Companion setup](standalone/README.md#openxr-games-without-a-game-folder-loader-experimental)

### Native SteamVR and LibOVR

Add the game's executable in **Cheeky Companion** and choose **Install Native
VR Proxy**. The OpenXR layer only starts in OpenXR games. The proxy gives
Cheeky a way to start while the game keeps its OpenVR or LibOVR runtime.
Companion connects for live settings, including eye calibration and game DLSS 5
where supported. On compatible OpenVR games, **Install OpenComposite** is the
alternative that switches the game to OpenXR for Cheeky Frame Gen and
**Headset image (Universal)** DLSS 5. [Choose a VR setup](USAGE.md#companion-app)

### Standalone

Use the **Standalone** ZIP for games that need a per-game loader, including
flat-screen games and games using OpenVR or LibOVR directly. Copy the
`CheekyFoveatedDLSS` folder and **one** loader beside the game executable.
Use `dxgi.dll` by default or `version.dll` if another mod owns `dxgi.dll`.
Press **F8** for Cheeky's in-game controls. [Standalone setup](standalone/README.md#standalone-installation)

### UEVR

1. Run `CheekyOpenXRSetup.exe` and open **Cheeky Companion** from the Start menu.
2. Press **Set up for UEVR** at the left. It puts Cheeky in UEVR for all games and adds the games UEVR was used with.
3. Turn your game on in Cheeky Companion, start it and inject UEVR with OpenXR. Settings are in Cheeky Companion and the F8 menu. [More about UEVR](uevr/README.md)

### Required VR setup

**For OpenXR, run `CheekyOpenXRSetup.exe` from the matching release. This is required even without an eye-tracked headset.** It installs the shared layer used for automatic stereo alignment and eye calibration. Install it once for all OpenXR games, and update it alongside Cheeky.

| Game's VR API | OpenXR installer |
| --- | --- |
| OpenXR, including UEVR in OpenXR mode | **Required** |
| OpenXR through SteamVR or OpenComposite | **Required** |
| Native OpenVR/SteamVR, such as ACC in SteamVR mode | Not needed; calibration is built in |
| Oculus LibOVR, such as R.E.A.L. VR with `PreferredAPI2=1` on Pimax | Not needed; calibration and Pimax gaze are built in |
| Flat-screen play | Not needed |

SteamVR's presence alone does not identify the game's API. OpenXR games still need the installer when SteamVR is their OpenXR runtime.

Keep **Automatic stereo alignment** and **Automatic eye calibration** enabled. Manual offsets are not a reliable replacement: eye assignments can change between loading videos, menus and gameplay.

### First launch

1. Enable DLSS in the game's graphics settings and open Cheeky's controls.
2. Start with the defaults and **Foveation center → Fixed**. Fixed placement still uses automatic stereo alignment and calibration in VR.
3. Enable the red alignment border. Verify it overlaps 100%, it should appear as one rectangle. If it does not in **Diagnostics → Eye calibration**, check for **Active** and correctly placed regions in both eyes. Turn the border off afterward.
4. Adjust fovea width/height, height offset and transition width to taste. Sliders apply on release.

If calibration stays inactive or reports manual fallback, check the installed layer and collect a support report. Do not rely on a manual eye-order adjustment staying correct across scenes, but you can use it to see the effect.

## Settings

Start with defaults, then compare native and foveated DLSS timings in the performance panel. Smaller foveas reduce processing cost; higher center supersampling improves center resolution at additional cost. Results depend on the game and GPU.

- **Eye tracking:** select **Runtime gaze (OpenXR / OpenVR / LibOVR)** only with a compatible eye-tracked headset and runtime. Quest 3 users should use **Fixed** with automatic alignment.
- **DLSS-NR (DLSS5):** experimental and off by default. Compatible NVIDIA runtimes must be supplied separately. Read the [DLSS-NR instructions](USAGE.md#experimental-dlss-nr-support) before enabling it.
- [Full settings reference](USAGE.md) · [Eye calibration details and limitations](EYE-CALIBRATION.md)

## Troubleshooting
1. Use latest DLSS files using DLSS Swapper
2. Make sure no overrides are set in NVidia Profile Inspector, NVidia App, or DLSS Swapper
3. Some games smear with certain center presets (for example, Preset K in Mortal Shell 2). Try another preset, including J, or enable **Fix motion-vector blur** beneath the center preset selector. This opt-in workaround copies only the center motion vectors to a zero-offset GPU texture; it fixed Preset K blur in AC Rally testing. It currently applies to DX12 NGX DLSS-SR with input-resolution motion vectors, including UEVR's lower hook. It adds GPU work, so leave it off in games that already look clear.
4. UEVR AFW supports DX12 SR and NR with fixed or gaze-driven coverage using the public AFW UEVR build. The focus area covers both eyes automatically; its AFW margin is on the Upscaling page. See the [AFW setup and compatibility notes](uevr/README.md#afw).
5. Eye Tracking: You can use https://github.com/maluoi/openxr-explorer to verify eye tracking works

## Eye tracking (experimental)

I do not own an eye tracked headset, however due to the open source nature of the
project @Williem3 was able to add in the initial implementaiton. I cannot fully validate
the eye tracking experience but rely on community reports if there are issues.

Eye tracking uses the OpenXR layer installed in the [main installation steps](README.md#installation).
It requires an eye-tracked headset and a runtime that supplies usable gaze input.
Automatic stereo alignment works without eye tracking; Quest 3 users should use
**Fixed** with **Automatic stereo alignment** and adjust **Height offset** as needed.

LibOVR games on Pimax, including R.E.A.L. VR in LibOVR mode, read gaze from the
game's own Pimax PVR session without OpenXR; see [LibOVR games and Pimax eye tracking](USAGE.md#libovr-games-and-pimax-eye-tracking).

To enable real tracking, select **Foveation center > Runtime gaze (OpenXR / OpenVR / LibOVR)**. For validation,
disable the game's built-in eye-tracked foveation, enable the red alignment border,
and open **Diagnostics > OpenXR eye tracking**. Check **System support**, **Gaze
action active**, **Tracking valid**, and **Using gaze**, along with stable, distinct
DLSS-view mappings for both eyes. **Eye gaze extension: Yes** alone does not mean
the headset supplies eye tracking.

Valid gaze sets both eye centers directly; it needs no manual stereo X offset.
SR and foveated NR share gaze and automatic alignment. NR continues tracking with
SR foveation disabled; **Use DLSS-SR size and shape** only links region settings.
Under **Advanced eye tracking**, **Fallback Fixed Offset** moves the tracking-loss
position up or down. Use **Preview fallback** to put the foveated region there with its red border while
you adjust it. The offset is saved with your settings, and the preview is temporary.
The fallback uses automatic alignment where available and manual placement otherwise.
Temporary signal loss, such as a blink, holds the last valid gaze for
**Hold gaze on signal loss** (default 400 ms, under **Advanced eye tracking**),
then moves the crop toward the fixed fallback over 150 ms. DLSS history carries
through the fallback and recovery while the crop size and view mapping stay the same.

Separate, packed and array-slice submissions can use marker calibration on D3D11 and D3D12. Quad views are not supported. See [Eye calibration](EYE-CALIBRATION.md) for path-specific limits.
Missing, stale, or ambiguous data also causes fallback. To test motion without an
eye tracker, use [Simulated gaze](DEVELOPMENT.md#simulated-gaze-no-eye-tracker-required); this does not validate real eye-tracker input or latency.

## Updating and removing

Close the game. For **OpenXR** and **UEVR**, run the new `CheekyOpenXRSetup.exe`; for UEVR, then press **Update for UEVR** in Cheeky Companion. Keep existing settings.

To remove the shared layer, uninstall **Cheeky OpenXR Support** in Windows **Settings → Apps**. Remove any per-game Standalone installation or UEVR plugin separately. OpenXR stereo calibration requires the shared layer.

## Compatibility and help

Previously tested games include Forza Horizon 6, Red Dead Redemption 2, Assetto Corsa Competizione, Stellar Blade Demo, and Hogwarts Legacy with UEVR. Compatibility varies by build and integration; this list is not a guarantee for every update. New OpenXR/D3D12 calibration paths still need broader game testing.

Use **Report an issue...** in Cheeky's panel to create a diagnostic ZIP and open a GitHub report. Describe the problem and attach the ZIP; nothing is uploaded automatically. [Report details](USAGE.md#reporting-a-problem)

## Development and support

[Build instructions](DEVELOPMENT.md)

### Show your appreciation
If Cheeky Foveated DLSS has given you smoother VR, extra FPS, or room to turn up the resolution, please consider donating.

[![Donate](assets/donate.svg)](https://donate.stripe.com/fZufZg5am97b0b12IO8ww00)

Any amount helps toward the goal of funding an eye tracked headset, donating is entirely optional. Cheeky Foveated DLSS is free and open source under the [GNU GPL v3](LICENSE); third-party components retain their own licenses. 
