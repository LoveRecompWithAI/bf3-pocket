<div align="center">

<img src="assets/demo-1.gif" alt="BF3 Pocket gameplay on iPhone" width="48%">
<img src="assets/demo-2.gif" alt="BF3 Pocket gameplay on iPhone" width="48%">
<br>
<img src="assets/demo-3.gif" alt="BF3 Pocket gameplay on iPhone" width="48%">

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
  exception is the short animated clips at the top of this page: screen recordings of this port running on an
  iPhone. The footage they show is © Electronic Arts / DICE, used for illustration only, and will be removed on
  request.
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

[Overview](#-overview) · [Features](#-features) ·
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
| 🤖 | **Offline local multiplayer** | Team Deathmatch & Conquest (plus experimental Rush / Squad DM) vs. up to 15 bots, 4 difficulty levels, realistic aim & Havok LOS checks, 100% local (no EA servers) |
| 🌐 | **Online P2P & LAN** | Direct UDP hole-punching P2P with WebSocket relay fallback, Bonjour LAN discovery, and optional self-hosted Cloudflare Workers lobby (`services/lobby-worker/`) |
| 💿 | **Direct ISO import** | Stream-extract your own Xbox 360 Disc 1 & Disc 2 `.iso` directly from the iOS Files picker (no full-ISO copy, auto Disc 1/2 detection, cancel/resume) |
| 🌍 | **EU languages & onboarding** | First-launch legal attestation (9 languages) and in-game language selector (`en, fr, de, es, it, pl, ru`) wired to Xbox 360 kernel settings |
| 🧪 | **Diagnostics** | Live FPS/frame-time HUD, stutter buckets, pacing trace, USB/LAN telemetry bridge, and non-regression test suite (`tests/run_regression.sh`) |

## 🛠️ Build & install

> You need **your own legal copy of Battlefield 3 for Xbox 360** as `.iso` images of your discs (Disc 2 for the single-player campaign, Disc 1 for multiplayer).
> Nothing from the game is included or downloaded by this project.

### Step 1: get the app

- **Option A — Prebuilt (easiest):** download `BF3Pocket-*-unsigned.ipa` from the [Releases](../../releases) page.
- **Option B — Build from source:** see [Build from source](#build-from-source) below.

### Step 2: sign and install it on your iPhone

Sign the IPA with **your own Apple ID** and install it with [xtool](https://github.com/xtool-org/xtool)
(`xtool install --usb BF3Pocket-*-unsigned.ipa`), Sideloadly, or AltStore. Enable *Developer Mode* on the iPhone
(Settings ▸ Privacy & Security). Nothing about your account is stored in this repository.

### Step 3: put your Xbox 360 `.iso` files on your iPhone (or an external USB drive)

Place your own Battlefield 3 Xbox 360 **Disc 2** (campaign) and **Disc 1** (multiplayer) `.iso` files anywhere accessible from the iOS **Files** app (On My iPhone, iCloud Drive, or an external USB-C drive). No PC extraction is needed.

### Step 4: first launch & automatic ISO import

1. Open **BF3 Pocket**.
2. Read and accept the **ownership attestation** and choose your **in-game language** (English, French, German, Spanish, Italian, Polish, or Russian).
3. Select your **Disc 2** (campaign) and **Disc 1** (multiplayer) `.iso` files in the iOS Files picker (together or one after the other — the app detects Disc 1 vs. Disc 2 automatically regardless of file names).
4. Wait for the **streaming extraction** to finish (the app reads directly from the `.iso` without duplicating the full 8.7 GB image, skips `$SystemUpdate`, shows progress + ETA, and supports cancel/resume).
5. Play! The **first launch is slower** while shaders and pipelines are compiled and cached; subsequent launches are much faster. You can delete extracted data anytime from the **Settings** menu.

### Step 5: enable full bots for Offline Multiplayer (`fun-bots`)

To play **Offline Local Multiplayer** with full tactical bots, you need both your **Disc 1 (Multiplayer) `.iso`** (imported in Step 4) and [**fun-bots**](https://github.com/Joe91/fun-bots) (not bundled in the IPA because `fun-bots` does not publish an open-source license):

1. Download **fun-bots** from [github.com/Joe91/fun-bots](https://github.com/Joe91/fun-bots) (latest release or *Code ▸ Download ZIP*) and unzip it.
2. Open the iOS **Files** app and copy the folder into **On My iPhone ▸ BF3App ▸ `fun-bots`** so the layout looks like:
   ```
   On My iPhone / BF3App / fun-bots /
     ├── ext/Server/__init__.lua
     ├── mapfiles/
     └── navzones/
   ```
3. Open **BF3 Pocket ▸ Local Multiplayer** — the menu will automatically detect it and display **`fun-bots ✓`**. (If you skip this step, the game still runs with basic built-in fallback bots.)

---

### Build from source

Requires Linux x86_64 (the scripts are written for it) or macOS, with CMake ≥ 3.20, Ninja, Clang, Python 3, Git,
[xtool](https://github.com/xtool-org/xtool) and a Swift toolchain (Swiftly) with the iOS SDK.

```bash
# 1. Clone
git clone https://github.com/LoveRecompWithAI/bf3-pocket.git && cd bf3-pocket

# 2. Fetch third-party sources into refs/ (XenonRecomp, MoltenVK, ...) and apply the XenonRecomp patch
./scripts/setup_refs.sh

# 3. Build MoltenVK for iOS (macOS), or drop a prebuilt MoltenVK.xcframework into
#    refs/moltenvk/MoltenVK/MoltenVK/static/
( cd refs/moltenvk/MoltenVK && ./fetchDependencies --ios && make ios )

# 4. Extract the three .xex executables from your Disc 2 image into xex/disc2/ (git-ignored)
#    for static recompilation: Default.xex, BF.Main.xex, Engine.BuildInfo.xex
./tools/regenerate_recomp.sh

# 5. Fetch SDL3 + the XMA FFmpeg once, then build the clean IPA (0 game files)
cmake -S . -B build-linux -G Ninja -DBF3_USE_SDL=ON
./ios/build_ipa.sh clean   # set IOS_SDK / SWBIN if your paths differ  ->  ios/BF3App.ipa
```

Then continue with **Step 2**, **Step 3**, and **Step 4** above.

**App icon.** The project ships without an icon. Add your own `ios/AppIcon.png` and re-add
`iconPath: AppIcon.png` to [`ios/xtool.yml`](ios/xtool.yml). Do not use official box art.

**Shader seed.** `ios/Sources/BF3Launcher/seed_shader_cache.h` is a generated, game-derived prewarm cache and is
not distributed. `ios/build_ipa.sh` creates an empty one automatically when it is missing.

**Requirements recap.**

| | Requirement |
|---|---|
| Device | **Tested only on an iPhone 16 Pro Max.** No other iPhone has been tried |
| iOS | 17.0+ |
| JIT | **Should not be needed**: the game code is recompiled ahead of time. Not verified on a device without JIT |
| Account | Free Apple ID (7-day signing) or a developer account |

> **Untested on other devices.** In theory any iPhone running iOS 17 or later should be able to run it, with or
> without JIT, but that has not been verified: it is a guess, not a promise. The app uses a lot of memory (about
> 4–5 GB on the tested phone), so devices with less RAM may be killed by iOS. If you try another device, please
> open an issue and tell us what happened.

The app asks for the `increased-memory-limit` and `extended-virtual-addressing` entitlements
([`ios/BF3.entitlements`](ios/BF3.entitlements)); expect a 4–5 GB working set.

## ▶️ Usage

1. Install the IPA and import your Disc 2 & Disc 1 `.iso` files directly from the app as described above.
2. Choose **Campaign** or **Local Multiplayer** (and optionally **Online P2P / LAN**) from the launch menu.
3. Pick a graphics preset and anti-aliasing mode in the graphics menu; edit the touch layout in the controls editor.
4. Logs are written to the app's Documents folder (`bf3_diagnostic.log`). Never post them without checking for
   personal data.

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
| Launcher says data is missing | Select your Xbox 360 Disc 2 (and Disc 1 for MP) `.iso` files in the built-in ISO importer |
| `missing .../xex/disc2/...` while regenerating | Put your extracted `.xex` files in `xex/disc2/` first (Step 4 of *Build from source*) |
| Link error for `libMoltenVK.a` | Build MoltenVK for iOS or add the prebuilt xcframework (see step 3) |
| Out-of-memory crash on launch | The app needs about 4–5 GB (tested on a phone with 8 GB); the entitlements in `ios/BF3.entitlements` must be signed in |
| Slow first boot | Shader/pipeline caches are being built; wait for the first run to finish |
| Performance on other iPhone models | 30 FPS pacing is resolved on iPhone 16 Pro Max; feedback and testing on other 8 GB+ iPhone models are welcome |
| Controller does nothing | Only Xbox controllers are tested; other brands are not implemented yet |
| App does not install | Check the signing identity and that the device is in Developer Mode |

## 🗺️ Roadmap

### 🤖 Help wanted: Bot AI system
Performance and frame pacing are now resolved on iPhone 16 Pro Max (validation on other iPhone models is still welcome).
Our **number one priority** for contributors is now the **offline multiplayer bot system**.

To get realistic bots working quickly, we relied on [**fun-bots**](https://github.com/Joe91/fun-bots) (the popular Battlefield 3 bot mod for Venice Unleashed by Joe91 and contributors) as our reference and built a compatibility layer in `runtime/mp/` (embedded Lua 5.4.7 interpreter without JIT, Frostbite 2 server player/spawn/input hooks, real Havok collision raycasts for line of sight, scored target selection, and a realistic aim model). Because `fun-bots` does not publish an open-source license, **none of its scripts or `.map` files are included in this repository or in the published IPA** — users who want to use it must supply their own copy in the app's Documents folder, otherwise the app falls back to the basic built-in bots.

If you can help improve the bot system — whether refining the compatibility layer, improving navigation/tactics/cover, adding Rush M-COM objectives and vehicle driving, or helping build a complete native open-source bot AI — your help will be hugely appreciated! Open an issue or a pull request, and feel free to ask questions.

### Next
- [x] Stable 30 FPS performance and frame pacing (verified on iPhone 16 Pro Max; needs validation on other iPhone models)
- [ ] Improve offline bot AI (navigation, tactics, Rush M-COM arming/disarming, bot vehicle driving, and native open-source bot AI)
- [ ] Support for other controllers (PlayStation, generic MFi, ...)
- [ ] Foliage / undergrowth streaming fixes
- [ ] Rare textures that never load
- [x] Offline local multiplayer vs. bots (TDM & Conquest) & P2P / LAN foundation
- [x] Direct Xbox 360 Disc 1 & Disc 2 ISO import on iOS
- [x] First-launch attestation & EU language selector
- [ ] Two-device real-world iOS P2P/NAT testing
- [ ] Repeatable build on macOS / Xcode

## 🤝 Contributing

Pull requests are welcome. Before opening one:

1. Never add game content, logs, dumps, images with personal data, certificates or keys.
2. Run `./scripts/check_repo.sh`; it must print `OK`.
3. Keep changes focused, document non-obvious behaviour in comments, and follow the existing style.
4. Open an issue first for large changes.

## 🙏 Credits

Inspired by [**IW4 Pocket**](https://github.com/MarkusSela/IW4-Pocket) by [MarkusSela](https://github.com/MarkusSela), the project that made me want to build my own port. Offline bot support was built with the help of [**fun-bots**](https://github.com/Joe91/fun-bots) (Joe91 and contributors, compatibility layer only — no `fun-bots` files included). Built on the work of the [mw2-recompiled-ios](https://github.com/vrcnx/mw2-recompiled-ios) project,
[XenonRecomp / XenosRecomp](https://github.com/hedge-dev/XenonRecomp), [Xenia](https://github.com/xenia-project/xenia),
[MoltenVK](https://github.com/KhronosGroup/MoltenVK), [SDL3](https://github.com/libsdl-org/SDL) and FFmpeg.
Full list with licenses: [`CREDITS.md`](CREDITS.md).

## 📄 License

[GNU GPL v3.0 or later](LICENSE). The runtime derives from a GPL-3.0 project, so the whole repository is GPL-3.0;
all dependencies are compatible. The license applies to the code in this repository only, never to any game content.
