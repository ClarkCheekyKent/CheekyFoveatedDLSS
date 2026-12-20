# Cheeky Foveated DLSS

Reduce the cost of DLSS Super Resolution by concentrating it on the center of the image. Cheeky Companion manages Cheeky for OpenXR, native SteamVR and LibOVR, and games played with UEVR.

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

Close the game and run **`CheekyCompanionSetup.exe`** from the release. It includes
Cheeky Companion, the shared runtime, and the files for OpenXR, native VR and
UEVR. Open **Cheeky Companion** from the Start menu and choose your setup.

### Native OpenXR

Add your game in **Cheeky Companion** and turn it on. The installed OpenXR layer
starts Cheeky in D3D11 and D3D12 games. SteamVR can be the OpenXR runtime for this
setup. [Companion setup](standalone/README.md#openxr-games-without-a-game-folder-loader-experimental)

### Native SteamVR and LibOVR

Add your game's executable in **Cheeky Companion** and open its **Diagnostics**.
**Install OpenComposite** switches compatible OpenVR games to OpenXR for Cheeky
Frame Gen and **Headset image (Universal)** DLSS 5. Some games and SteamVR
features may be incompatible. **Install Native VR Proxy** keeps native SteamVR
or LibOVR and supports live settings, eye calibration and game DLSS 5 where
available. [Choose a VR setup](USAGE.md#companion-app)

### UEVR

1. Choose **Set up for UEVR** in Cheeky Companion. It installs the bridge and menu script in UEVR's folder and adds your UEVR games.
2. Turn the game on in Companion, start the game and inject UEVR in OpenXR mode.
3. Use Companion or press **F8** in the game to change settings. [UEVR setup](uevr/README.md#installation)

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
3. Some games smear with certain center presets (for example, Preset K in Mortal Shell 2). Try another preset, including J, or enable **Fix motion-vector blur** beneath the center preset selector. This opt-in workaround copies only the center motion vectors to a zero-offset GPU texture. It fixed Preset K blur in AC Rally testing. It applies to DX12 and Vulkan NGX DLSS-SR with input-resolution motion vectors, including UEVR's DX12 lower hook. It adds GPU work, so leave it off in games that already look clear.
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

Close your games and use **Update** in Companion or run the new
`CheekyCompanionSetup.exe`. For UEVR, also choose **Update for UEVR** in Companion
when offered. Per-game settings carry over.

Uninstall **Cheeky Companion** from Windows **Settings → Apps**. This removes the
shared installation and managed Native VR Proxies. To remove Cheeky from UEVR as
well, remove its bridge and script from the UEVR folder.

## Compatibility and help

Previously tested games include Forza Horizon 6, Red Dead Redemption 2, Assetto Corsa Competizione, Stellar Blade Demo, and Hogwarts Legacy with UEVR. Compatibility varies by build and integration; this list is not a guarantee for every update. New OpenXR/D3D12 calibration paths still need broader game testing.

Use **Report an issue...** in Cheeky's panel to create a diagnostic ZIP and open a GitHub report. Describe the problem and attach the ZIP; nothing is uploaded automatically. [Report details](USAGE.md#reporting-a-problem)

## Development and support

[Build instructions](DEVELOPMENT.md)

### Show your appreciation
If Cheeky Foveated DLSS has given you smoother VR, extra FPS, or room to turn up the resolution, please consider donating.

[![Donate](assets/donate.svg)](https://donate.stripe.com/fZufZg5am97b0b12IO8ww00)

Any amount helps toward the goal of funding an eye tracked headset, donating is entirely optional. Cheeky Foveated DLSS is free and open source under the [GNU GPL v3](LICENSE); third-party components retain their own licenses. 
