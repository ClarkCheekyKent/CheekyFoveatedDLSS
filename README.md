<p align="center">
  <img src="assets/banner.png" alt="Cheeky Companion. More FPS in VR, with full sharpness where you look." width="100%">
</p>

<p align="center">
  Foveated upscaling, foveated frame generation and DLSS 5 for PC VR, all from one app.
</p>

<p align="center">
  <a href="https://discord.gg/D5T5NwNZK"><img alt="Join the Discord" src="https://img.shields.io/badge/Discord-Join%20us%20on%20Flat2VR-5865F2?style=for-the-badge&logo=discord&logoColor=white"></a>
  <a href="https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS/releases/latest"><img alt="Download" src="https://img.shields.io/github/v/release/ClarkCheekyKent/CheekyFoveatedDLSS?style=for-the-badge&label=Download&color=E09F54"></a>
  <a href="LICENSE"><img alt="License: GPL v3" src="https://img.shields.io/badge/License-GPLv3-7F221F?style=for-the-badge"></a>
</p>

<p align="center">
  <sub>Cheeky has its own channel in the Flat2VR Discord. Already a member? <a href="https://discord.com/channels/747967102895390741/1553219389258465350">Jump straight to it</a>.</sub>
</p>

<p align="center">
  <img src="assets/screenshots/overview.png" alt="Cheeky Companion, Overview page" width="800">
</p>

## What is Cheeky?

Your eyes only see fine detail in a small spot at the center of your vision. Cheeky puts the GPU's effort there. The area you're looking at gets full-quality DLSS, frame generation and DLSS 5, and the rest of the image gets a lighter, cheaper version you won't notice.

The result is more frames per second without a blurrier picture. With an eye-tracked headset, the sharp area follows your eyes and can be even smaller.

Everything is set up and tuned from **Cheeky Companion**, a desktop app that finds your games, turns Cheeky on for each one, launches them, and changes settings live while you play.

---

## Highlights

### 🎯 Foveated upscaling

<p align="center"><img src="assets/screenshots/upscaling.png" alt="Upscaling page" width="800"></p>

Full-quality DLSS Super Resolution runs on the area you're looking at, and a faster DLSS pass at lower resolution covers the rest, blended so you can't see the seam. You choose the size, shape and softness of the sharp area, and separate DLSS presets for the center and the edges.

**Works with** any game that uses DLSS, in D3D11, D3D12 and Vulkan, including Ray Reconstruction games.

### 🎞️ Foveated frame generation

<p align="center"><img src="assets/screenshots/framegen.png" alt="Frame Gen page" width="800"></p>

Adds generated frames between the game's own, so your headset gets a smooth frame rate even when the game can't keep up. The center gets the best method and the edges a cheaper one, so the extra frames cost less.

**Supports** 2x, 3x and 4x, plus an automatic multiplier that follows the load. Choose **NVIDIA DLSS-G**, whose file Companion downloads in one click, **optical flow (Optiflow)**, which also works in games without DLSS, or very lightweight **DLSS Vectors** methods that reuse the game's own motion vectors for even more performance. It runs in OpenXR games on D3D11, D3D12 and Vulkan. Vulkan games use Optiflow.

### ✨ DLSS 5

<p align="center"><img src="assets/screenshots/dlss5-applyto.png" alt="DLSS 5 page" width="800"></p>

NVIDIA's neural rendering model, focused on where you look so you get the look without paying for the whole frame.

**Run it where you want:**
- **After upscaling** for the best image.
- **Before upscaling** for more speed.
- **Universal DLSS 5**, on the headset image itself, for games **with no DLSS at all**.

**Two foveated modes, both eye tracked:**
- **Simple Focus Area:** DLSS 5 runs in a rectangle where you look.
- **Warp around Gaze:** the area you look at keeps full detail and the image around it is compressed, so DLSS 5 covers more of your view for less GPU work.

To make DLSS 5 follow your eyes, turn off **Disable eye tracking for DLSS-NR** on the DLSS 5 page. It's on by default, which keeps the DLSS 5 area fixed.

Choose Standard, Natural or Cinematic styles and up to three passes. The NVIDIA file it needs is a **one-click download** in Companion, shared by all your games.

### 👁️ Eye tracking, alignment and FOV crop

<p align="center"><img src="assets/screenshots/headset.png" alt="Headset page" width="800"></p>

- **Eye tracking.** With an eye-tracked headset, the sharp area follows your gaze and holds steady through blinks. It works through OpenXR, SteamVR and Oculus/Pimax runtimes.
- **No eye tracker? No problem.** Automatic stereo alignment and eye calibration line the sharp area up in both eyes on any headset, Quest 3 included, with no manual offsets.
- **FOV crop.** Trims the edges of each eye that you barely see, so the game renders fewer pixels. Use the simple horizontal and vertical sliders, or set each edge on its own. Turn on **Preview crop** while you adjust it: Cheeky blacks out the cropped area in the headset and flashes a red edge, so you see exactly what gets cut. It works in stereo OpenXR games on D3D11 and D3D12.

---

## Get started

### 1. Install

Download **`CheekyCompanionSetup.exe`** from the [latest release](https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS/releases/latest) and run it. That's the whole install: one installer, with no ZIPs to extract and no files to copy into game folders. It sets up Cheeky for OpenXR, native SteamVR/Oculus and UEVR games, and adds **Cheeky Companion** to the Start menu.

### 2. Add your games

<p align="center"><img src="assets/screenshots/add-games.png" alt="Add games page" width="800"></p>

Click **Add Game +**. Companion lists the games installed through Steam, Epic Games and Xbox, and notes which ones already have a UEVR profile. Pick yours, or browse to any game's executable. Then turn on **Cheeky in this game**.

### 3. Press Launch

Press **Launch** in Companion, or start the game the way you usually do. OpenXR games pick Cheeky up by themselves.

#### Auto Inject for UEVR games

<p align="center"><img src="assets/screenshots/auto-inject-steps.png" alt="Auto Inject steps" width="560"></p>

Auto Inject gets UEVR games from the desktop into VR with one click. When you press **Launch**, Cheeky starts the game and then **reads the screen**. It waits for text such as "Press any key", presses the key to get past splash and title screens, and **injects UEVR at the right moment**. Then it starts UEVR minimised and attaches it for you.

- Build the steps yourself: wait for text on screen or a fixed delay, then press a key or inject.
- Start from a ready-made template such as **Press Any** or **Inject after 60 s**, or copy the steps from another game.
- Choose which UEVR build to inject, and how long to wait before giving up.

Click **Set up for UEVR** once, then turn on **Auto Inject** from the arrow beside Launch.

### 4. Tune it while you play

Changes in Companion reach the game instantly and save on their own. In the game, press **F8** for the same menu, on your desktop and in the headset.

---

## Built-in conveniences

### Automatic updates

<p align="center"><img src="assets/screenshots/diagnostics-updates.png" alt="Updates in Diagnostics" width="396"></p>

Companion checks for a new version each time it starts and shows an update card on the Overview page. Click **Update** and it downloads, verifies and installs the new version, then reopens itself. Nothing installs without your click.

### One-click DLSS 5 and DLSS-G downloads

DLSS 5 and DLSS-G frame generation need files from NVIDIA that most games don't ship. Companion gets them for you: click **Download** on the DLSS 5 or Frame Gen page and it fetches the right version, checks it, and shares it with every game. There's nothing to hunt down or copy into game folders.

### OpenComposite in one click

<p align="center"><img src="assets/screenshots/opencomposite-card.png" alt="Choose how Cheeky starts" width="720"></p>

SteamVR games need OpenXR for frame generation and Universal DLSS 5. When Companion finds one, it offers to install OpenComposite for you, with a backup of the original file and a one-click roll back. If you'd rather stay on SteamVR, **Cheeky Hook** keeps it, with live settings, eye calibration and game DLSS 5.

### And more

- **DLSS version check.** Companion shows the game's DLSS versions and points you to DLSS Swapper when they're out of date.
- **Performance overlay** in the headset, with fps, GPU and VRAM. Press **Alt+P** in game to cycle its modes.
- **Quick toggles:** **Alt+Shift+/** turns foveated upscaling on and off, and **Alt+Shift+.** does the same for DLSS 5, for instant before and after comparisons.
- **Per-game settings,** so every game keeps its own setup.

---

## Works with

| | |
| --- | --- |
| **Headsets** | Any OpenXR, SteamVR or Oculus headset: Quest, Pimax, Varjo, Galaxy XR and more. Eye tracking where the headset has it. |
| **Native VR games** | OpenXR games, SteamVR games through OpenComposite or Cheeky Hook, and Oculus (LibOVR) games. Quad-view games like DCS and MSFS 2024. |
| **VR mods** | UEVR (including AFW) and R.E.A.L. VR |
| **Graphics** | Direct3D 11, Direct3D 12 and Vulkan |

## Requirements

- Windows 10 or 11, 64-bit
- An NVIDIA GPU
- Foveated upscaling needs a game with DLSS. DLSS 5 and Optiflow frame generation also work in OpenXR games without it.

## Need help?

- Check **Diagnostics** in Companion. It lists problems it finds, with a button to fix each one.
- If the center looks smeared, try another center preset under Upscaling.
- Ask in the Cheeky channel on the [Flat2VR Discord](https://discord.gg/D5T5NwNZK) or [open an issue](https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS/issues).

Every setting is explained in the [settings guide](USAGE.md). To build Cheeky yourself, see [DEVELOPMENT.md](DEVELOPMENT.md).

## Show your appreciation

If Cheeky has given you smoother VR, extra FPS, or room to turn up the resolution, please consider donating.

[![Donate](assets/donate.svg)](https://linktr.ee/clarkcheekykent)

Any amount helps toward the goal of funding an eye-tracked headset. Donating is entirely optional.

## License

Cheeky is free and open source under the [GNU GPL v3](LICENSE). Third-party components keep their own licenses.
