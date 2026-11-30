<div align="center">

<img src="assets/intro.gif" alt="Battlefield 3 intro" width="100%">

# BF3 Pocket

### Battlefield 3 (Xbox 360), natively on iPhone.

![License](https://img.shields.io/badge/license-GPL--3.0-blue)
![Platform](https://img.shields.io/badge/platform-iOS%2017%2B-black?logo=apple)
![Arch](https://img.shields.io/badge/arch-ARM64-orange)
![Renderer](https://img.shields.io/badge/renderer-Vulkan%20%E2%86%92%20Metal-red)
![C++](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus)
![Objective-C](https://img.shields.io/badge/Objective--C-launcher-438eff)
![Swift](https://img.shields.io/badge/Swift-6-F05138?logo=swift)
![Status](https://img.shields.io/badge/status-experimental-yellow)

</div>

---

## ⚠️ Legal notice — read first

- **This repository does NOT contain the game and provides no game files.** It contains only original source code.
  No executable, data, archive, texture, shader, sound, map, script, dump or EA/DICE binary is included. The only
  exception is the short animated clip at the top of this page, taken from the game's intro: it is © Electronic Arts /
  DICE, shown for illustration only, and will be removed on request.
- **Prebuilt IPA.** The IPA attached to the GitHub Releases is a build of this project. Like any build of this
  project, it embeds the game's code recompiled for ARM64, which is derived from the game's executable.
  It contains **no game data** (no assets, textures, videos, sounds, maps) and you still need your own legal
  copy of the game's data to run it. It is provided as-is and will be removed on request.
- **You must own a legal copy of Battlefield 3 for Xbox 360 (original disc)** and extract the data yourself with your
  own tools. This project gives no links, no help and no instructions for obtaining the game by any other means.
- **Unofficial project.** Not affiliated with, endorsed or approved by Electronic Arts Inc. or DICE. Battlefield and
  related marks belong to their respective owners. No official logos or images are used here.
- **Educational and preservation purposes.** Provided **"as is", without warranty** of any kind. See
  [`LICENSE`](LICENSE).

---

## 📖 Table of contents

[Overview](#-overview) · [Features](#-features) · [Requirements](#-requirements) ·
[Build & install](#-build--install) · [Usage](#-usage) · [Controls](#-controls) · [Architecture](#-architecture) ·
[Troubleshooting](#-troubleshooting) · [Roadmap](#-roadmap) · [Contributing](#-contributing) ·
[Credits](#-credits) · [License](#-license)

## 🎯 Overview

BF3 Pocket runs the Xbox 360 build of Battlefield 3 as a **native ARM64 iOS app**. There is no emulator in the loop:

1. **Static recompilation** — [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) turns the PowerPC code of
   *your* game binaries into C++, built with `-mcpu=apple-a18`.
2. **A Xbox 360 runtime** (`runtime/`) provides the kernel, memory, threads, audio (XMA) and the Xenos GPU command
   processor.
3. **A Vulkan renderer** (`runtime/gpu/vulkan/`) translates Xenos shaders to SPIR-V and draws through
   **MoltenVK → Metal**.
4. **An iOS launcher** (`ios/`) finds your game data, handles touch input, the controller and the graphics menu.

```
 your XEX ─ XenonRecomp ─▶ C++ ─▶ ARM64      Xenos shaders ─▶ SPIR-V ─▶ MoltenVK ─▶ Metal
                 runtime (kernel · memory · XMA · GPU) ◀── touch / Xbox controller
```

## ✨ Features

| | Feature | Details |
|---|---|---|
| 🎨 | **Metal rendering** | Xenos → SPIR-V → MoltenVK → Metal; shader and pipeline caches, async pipeline compilation |
| ⏱️ | **Stable 30 FPS** | Locked 30 Hz simulation (Frostbite 2 logic is tied to it) with regular frame pacing and a 1 % low readout |
| 🖼️ | **Textures loaded** | Streaming pools enlarged and mips preloaded (`Texture.SkipMipmapCount`), no per-frame allocations |
| 🕹️ | **Customizable touch controls** | Call of Duty Mobile–style layout, drag-and-drop edit mode, opacity and size settings |
| 🎯 | **Aim + fire in one tap** | Dedicated *ADS + Fire* button; ADS can be toggle or hold |
| 🏃 | **Auto-sprint** | Push the stick to the sprint zone to lock sprinting; any action cancels it |
| ⚙️ | **Graphics menu** | **Low / Medium / High** presets plus shadows, post-processing, particles and view-distance levels |
| 🔲 | **Anti-aliasing** | **FXAA / SMAA / TAA** post-process passes and **MSAA** when the device supports it |
| 🎮 | **Xbox controller** | Tested with an Xbox Series X controller (same controls as the original game); hot-plug through `GameController` / SDL3 |
| 🧪 | **Diagnostics** | Live FPS/frame-time HUD, stutter buckets, pacing trace, USB/LAN telemetry bridge |

## 📋 Requirements

| | Minimum | Tested / recommended |
|---|---|---|
| Device | iPhone with A17 Pro or newer, 8 GB RAM | iPhone 16 Pro Max |
| iOS | 17.0+ | 17+ with JIT-capable sideloading |
| Build host | Linux x86_64 or macOS with CMake ≥ 3.20, Ninja, Clang, Python 3, Git | Linux x86_64 (the scripts are written for it) |
| Toolchain | [xtool](https://github.com/xtool-org/xtool) + Swift (Swiftly) + iOS SDK | — |
| MoltenVK | iOS static library (`make ios`, needs macOS) or a prebuilt `MoltenVK.xcframework` | — |
| Game | **Your own** Battlefield 3 (Xbox 360) disc, disc 2 (single-player campaign), extracted | — |
| Account | Free Apple ID (7-day signing) or developer account | Developer account (extended memory entitlement) |

The app asks for the `increased-memory-limit` and `extended-virtual-addressing` entitlements
([`ios/BF3.entitlements`](ios/BF3.entitlements)); expect a 4–5 GB working set.

## 🛠️ Build & install

**Prebuilt IPA:** download `BF3Pocket-*-unsigned.ipa` from the [Releases](../../releases) page and sign/install it
with your own Apple ID (xtool, Sideloadly, AltStore, ...). You still need your own game data (see *Usage*).

**Or build it yourself:**

```bash
# 1. Clone
git clone https://github.com/LoveRecompWithAI/bf3-pocket.git && cd bf3-pocket

# 2. Fetch third-party sources into refs/ (XenonRecomp, MoltenVK, ...) and apply the XenonRecomp patch
./scripts/setup_refs.sh

# 3. Build MoltenVK for iOS (macOS), or drop a prebuilt MoltenVK.xcframework in
#    refs/moltenvk/MoltenVK/MoltenVK/static/
( cd refs/moltenvk/MoltenVK && ./fetchDependencies --ios && make ios )

# 4. Put YOUR extracted game files under xex/  (git-ignored):
#      xex/disc2/Default.xex  xex/disc2/BF.Main.xex  xex/disc2/Engine.BuildInfo.xex
#    Extract them from your own disc with a tool of your choice.

# 5. Recompile your binaries locally (generates recomp/ppc*/, never committed)
./tools/regenerate_recomp.sh

# 6. Populate dependency sources once (SDL3 + XMA FFmpeg), then build the IPA
cmake -S . -B build-linux -G Ninja -DBF3_USE_SDL=ON
./ios/build_ipa.sh        # uses IOS_SDK and SWBIN env vars if your paths differ

# 7. Install with xtool (USB) and launch
xtool install --usb ios/BF3App.ipa
```

Apple will not let the app run without signing: `xtool` signs with your own Apple ID / team. Nothing about your
account is stored in this repository.

**App icon.** The project ships without an icon. Add your own `ios/AppIcon.png` and re-add
`iconPath: AppIcon.png` to [`ios/xtool.yml`](ios/xtool.yml). Do not use official box art.

**Shader seed.** `ios/Sources/BF3Launcher/seed_shader_cache.h` is a generated, game-derived prewarm cache and is
not distributed. `ios/build_ipa.sh` creates an empty one automatically when it is missing.

## ▶️ Usage

1. Copy your extracted game folder (it must contain `BF.Main.xex` and `Data/layout.toc`) into the app's
   **Documents** folder: Finder / Files app → *BF3 Pocket*, or any file-transfer tool (file sharing is enabled).
2. Launch the app. If the data is not found, the launcher shows an install-help screen.
3. The first launch compiles shaders and pipelines and is slow; later launches reuse the on-disk caches.
4. Open the **graphics menu** to pick *Low / Medium / High* and an anti-aliasing mode.
5. Logs are written to the app's Documents folder (`bf3_diagnostic.log`). Read them on your computer; never post
   them without checking for personal data.

Debug helpers: [`tools/ios_usb_debug.py`](tools/ios_usb_debug.py) streams live telemetry over USB or Wi-Fi
(`BF3_DEVICE_IP=<phone ip>` for LAN), see [`docs/DEBUGGING.md`](docs/DEBUGGING.md).

## 🎮 Controls

**Controller.** The controls are the same as the Xbox 360 original, so you can play with an Xbox controller.
It has been **tested with an Xbox Series X controller**. Other controllers (PlayStation DualSense/DualShock, generic
MFi, ...) are **untested** and will most likely **not work** until their mapping is implemented. Contributions welcome.

**Touch.**

| Action | Control |
|---|---|
| Move | Left virtual stick |
| Fire | Large fire button (left and right variants) |
| Aim (ADS) | *Aim* button, toggle or hold |
| **Aim + fire** | *Aim + Fire* button, one tap |
| Auto-sprint | Push the left stick into the sprint zone; any action cancels it |
| Jump | Jump button |
| Edit layout | Controls editor: drag, resize, set opacity, then save |

## 🏗️ Architecture

```
ios/        Swift package, Objective-C launcher, entitlements, Info.plist, build_ipa.sh
runtime/    Xbox 360 runtime: kernel/, gpu/, gpu/vulkan/, apu/, menu/, online/
recomp/     XenonRecomp configs + header templates (generated code is git-ignored)
tools/      stub generator, recompile script, USB/LAN debug bridge
scripts/    setup_refs.sh (clone third-party sources), check_repo.sh (pre-push guard)
third_party/ build glue for the XMA FFmpeg fork, RenderDoc API header
docs/       ARCHITECTURE, MEMORY_MAP, DEBUGGING, KNOWN_ISSUES
```

Start with [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) (file-by-file map) and
[`docs/MEMORY_MAP.md`](docs/MEMORY_MAP.md).

## 🩺 Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Launcher says data is missing | `BF.Main.xex` and `Data/layout.toc` must sit directly in Documents or one folder below it |
| `missing .../xex/disc2/...` while regenerating | Put your extracted binaries in `xex/disc2/` first |
| Link error for `libMoltenVK.a` | Build MoltenVK for iOS or add the prebuilt xcframework (see step 3) |
| Out-of-memory crash on launch | Use a device with 8 GB RAM; the entitlements in `ios/BF3.entitlements` must be signed in |
| Slow first boot | Shader/pipeline caches are being built; wait for the first run to finish |
| Occasional duplicated frames / low 1 % low | Known, top priority; see [`docs/KNOWN_ISSUES.md`](docs/KNOWN_ISSUES.md) |
| Controller does nothing | Only Xbox controllers are tested; other brands are not implemented yet |
| App does not install | Check the signing identity and that the device is in Developer Mode |

## 🗺️ Roadmap

### 🔥 Help wanted: frame-time stability
The game runs at **30 FPS most of the time**, but the **1 % low is still rough** and some frames are shown twice.
This is the number one problem of the project. If you can help, you will have my huge gratitude: profiling,
frame pacing, shader/pipeline compilation hitches, memory streaming, anything. Start with
[`docs/KNOWN_ISSUES.md`](docs/KNOWN_ISSUES.md) (how to measure, what is already done, ideas to try) and open an
issue or a pull request. Do not hesitate to ask questions.

### Next
- [ ] Remove the remaining frame-time stutter and improve the 1 % low
- [ ] Support for other controllers (PlayStation, generic MFi, ...)
- [ ] Foliage / undergrowth streaming fixes
- [ ] Rare textures that never load
- [ ] Multiplayer groundwork (`runtime/online/`)
- [ ] Repeatable build on macOS / Xcode
- [ ] Localised launcher and controls UI

## 🤝 Contributing

Pull requests are welcome. Before opening one:

1. Never add game content, logs, dumps, images with personal data, certificates or keys.
2. Run `./scripts/check_repo.sh`; it must print `OK`.
3. Keep changes focused, document non-obvious behaviour in comments, and follow the existing style.
4. Open an issue first for large changes.

## 🙏 Credits

Inspired by [**IW4 Pocket**](https://github.com/MarkusSela/IW4-Pocket) by [MarkusSela](https://github.com/MarkusSela), the project that made me want to build my own port. Built on the work of the [mw2-recompiled-ios](https://github.com/vrcnx/mw2-recompiled-ios) project,
[XenonRecomp / XenosRecomp](https://github.com/hedge-dev/XenonRecomp), [Xenia](https://github.com/xenia-project/xenia),
[MoltenVK](https://github.com/KhronosGroup/MoltenVK), [SDL3](https://github.com/libsdl-org/SDL) and FFmpeg.
Full list with licenses: [`CREDITS.md`](CREDITS.md).

## 📄 License

[GNU GPL v3.0 or later](LICENSE). The runtime derives from a GPL-3.0 project, so the whole repository is GPL-3.0;
all dependencies are compatible. The license applies to the code in this repository only, never to any game content.
