# Credits & third-party notices

BF3 Pocket is licensed under **GPL-3.0-or-later** (see [`LICENSE`](LICENSE)). The runtime descends from a GPL-3.0
project, which is why the whole repository is GPL-3.0. Every dependency below is compatible with that choice.

## Inspiration

| Project | Author | License | Note |
|---|---|---|---|
| [IW4 Pocket](https://github.com/MarkusSela/IW4-Pocket) | MarkusSela | Apache-2.0 | iOS port of Modern Warfare 2 that inspired this project. Thank you. |

## Code this project is derived from or ports

| Project | Author | License | Use |
|---|---|---|---|
| [mw2-recompiled-ios](https://github.com/vrcnx/mw2-recompiled-ios) | vrcnx and contributors | **GPL-3.0** | The runtime (kernel layer, guest memory, GPU command processor, Vulkan/MoltenVK renderer, iOS launcher) descends from it. Its patch for XenonRecomp is applied by `scripts/setup_refs.sh`. |
| [Xenia](https://github.com/xenia-project/xenia) | Xenia project | **BSD-3-Clause** | Reference for Xenos microcode layout, register tables, texture tiling/layout, kernel behaviour; the XMA context decoder in `runtime/apu/xma.cpp` is a port. Field layouts and algorithms follow Xenia (noted in source comments). |

> Xenia BSD-3-Clause notice — Copyright (c) Ben Vanik and the Xenia Project contributors (see the Xenia repository for the exact notice). All rights
> reserved. Redistribution and use in source and binary forms, with or without modification, are permitted provided
> that the following conditions are met: redistributions of source code must retain the above copyright notice, this
> list of conditions and the following disclaimer; redistributions in binary form must reproduce the above copyright
> notice, this list of conditions and the following disclaimer in the documentation and/or other materials provided
> with the distribution; neither the name of the copyright holder nor the names of its contributors may be used to
> endorse or promote products derived from this software without specific prior written permission. THIS SOFTWARE IS
> PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND.

## Tools and libraries used at build time (fetched, not vendored)

`scripts/setup_refs.sh` clones these into `refs/` (git-ignored). Check each project's own license file after cloning.

| Project | License | Use |
|---|---|---|
| [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) (hedge-dev) | MIT | Static recompiler PowerPC → C++; also supplies `XenonUtils` (XEX loading), `simde`, `tiny-AES-c`, `TinySHA1`, `libmspack`, `fmt`, `xxHash` |
| [XenosRecomp](https://github.com/hedge-dev/XenosRecomp) (hedge-dev) | MIT | Xenos shader recompilation reference |
| [MoltenVK](https://github.com/KhronosGroup/MoltenVK) (Khronos / The Brenwill Workshop) | Apache-2.0 | Vulkan → Metal layer linked into the iOS app |
| [SDL3](https://github.com/libsdl-org/SDL) (libsdl.org) | zlib | Window, audio, gamepad (`FetchContent`, tag `release-3.2.8`) |
| [FFmpeg, XMA fork](https://github.com/has207/FFmpeg) (FFmpeg developers, has207) | LGPL-2.1-or-later | XMA2 audio decoding, built as a static library from `third_party/ffmpeg-xenia/` (only build config headers are in this repo) |
| [extract-xiso](https://github.com/XboxDev/extract-xiso) | BSD-style (see its `LICENSE.TXT`) | Optional: extracting **your own** disc image |
| [xtool](https://github.com/xtool-org/xtool) | MIT | Building/signing the IPA from Linux/macOS |

Third-party libraries bundled inside XenonRecomp keep their own licenses: simde (MIT), tiny-AES-c (Unlicense),
TinySHA1 (public domain / MIT), libmspack (LGPL-2.1), fmt (MIT), xxHash (BSD-2-Clause), tomlplusplus (MIT).

## Files included in this repository from other projects

| File | Origin | License |
|---|---|---|
| `third_party/lua54/` | [Lua 5.4.7](https://www.lua.org/), Lua.org, PUC-Rio (`Copyright (C) 1994-2024 Lua.org, PUC-Rio`) | MIT (interpreter only, no JIT; used for optional user-supplied bot scripts) |
| `third_party/renderdoc/renderdoc_app.h` | [RenderDoc](https://github.com/baldurk/renderdoc), Baldur Karlsson | MIT (header carries its own notice) |
| `third_party/ffmpeg-xenia/*.h`, `*.c` | Generated FFmpeg configuration for the XMA build | LGPL-2.1-or-later |

> **Optional bot scripts note:** The runtime includes an optional compatibility bridge for user-supplied Venice Unleashed Lua bot scripts (such as [fun-bots](https://github.com/Joe91/fun-bots)). Because `fun-bots` does not publish an open-source license, **no `fun-bots` code or `.map` data is included in this repository or in any published IPA**.

## Compatibility summary

GPL-3.0 can include MIT, BSD-2/3, zlib, Apache-2.0, LGPL-2.1-or-later and public-domain code. MIT was **not** chosen
for this repository because the runtime derives from a GPL-3.0 project, which requires derivative works to be
GPL-3.0.

## Trademarks

Battlefield, Frostbite and related marks belong to Electronic Arts Inc. / EA DICE. Xbox 360 is a trademark of
Microsoft. Apple, iPhone, iOS and Metal are trademarks of Apple Inc. This project is not affiliated with or
endorsed by any of them.
