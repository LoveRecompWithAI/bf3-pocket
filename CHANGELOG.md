# Changelog

All notable changes to **BF3 Pocket** are documented in this file.

## [0.2.0] - 2026-12-02

### Added
- **Offline Local Multiplayer vs. Bots** (`runtime/mp/`, `ios/Sources/BF3Launcher/mp_menu.m`):
  - Full Team Deathmatch and Conquest support (plus experimental Rush / Squad DM) across all Disc 1 MP maps, 0–15 bots, 4 difficulty levels (Easy, Normal, Hard, Expert), and real ticket/kill match rules.
  - Native Havok server collision raycasts (`DontCheckCharacter`, `DontCheckWater`, `DontCheckRagdoll`, real material flags) for strict line-of-sight checks (99%+ clear LOS, zero wall-shooting).
  - Scored multi-candidate target selection (`O7`, re-evaluated 3–4×/s in rotation) treating human and bot enemies equally by distance, FOV, immediate threat, and hysteresis.
  - Realistic, fair bot aim model (`O8`): difficulty-scaled reaction delay with angle/distance penalties, progressive spring-damped turning with slight overshoot, dynamic error cone, body-mass aiming with low headshot ratio (5–10% on Hard), controlled bursts/pauses/reload, and suppression under fire.
  - Optional Lua 5.4.7 interpreter (MIT, no JIT) compatibility host for user-supplied bot scripts, plus built-in fallback bots when no external scripts are installed.
  - Frame-rate governor protecting 30 FPS on mobile devices.
- **Direct Xbox 360 ISO Import** (`runtime/mp/xiso_import.{h,cpp}`, `ios/Sources/BF3Launcher/iso_import.m`):
  - Import your own Disc 1 & Disc 2 `.iso` (XISO / GDF, including XGD3) directly from the iOS Files picker without copying the full ISO, with automatic Disc 1/2 detection, EU integrity validation, streaming extraction (skipping `$SystemUpdate`), ETA progress, cancel/resume, and one-tap deletion of extracted data.
- **First-Launch Legal Attestation & EU Language Selector** (`ios/Sources/BF3Launcher/onboarding.m`, `runtime/kernel/xam.cpp`):
  - Versioned ownership attestation in 9 languages; EU language selection (`en, fr, de, es, it, pl, ru`) wired to Xbox 360 `XGetLanguage` / `ExGetXConfigSetting(0x0009)` / `XGetGameRegion(0x02FF)`.
- **Online P2P Multiplayer & LAN Discovery** (`runtime/online/p2p.{h,cpp}`, `ios/Sources/BF3Launcher/online_menu.m`, `services/lobby-worker/`):
  - STUN + UDP hole-punching P2P tunnel with automatic WebSocket relay fallback, Bonjour LAN discovery (`_bf3recomp._udp.`), public/private 6-character room codes, and a deployable Cloudflare Workers signaling service.
- **Clean vs. Personal Build Targets** (`ios/build_ipa.sh`) and single-command Linux non-regression test suite (`tests/run_regression.sh`).

### Fixed
- **Lost human bullets in local MP** (`runtime/kernel/input.cpp`, `runtime/bf3_transition.cpp`):
  - Held touch button/trigger latches across all `XamInputGetState` polls within the same 30 Hz frame (fixing 14–16% dropped short taps when polled up to 4×/frame).
  - Deduplicated server-side damage fallback for human players in offline local MP (`Hook_ServerSoldierDamage`), eliminating silently dropped server hits (`humanSrvDropped = 0`).
- **Bots ignoring the human player** (`runtime/mp/lua_overrides.inc`):
  - Registered the local human player in `BotManager._ActivePlayers` so server visibility checks and scored target selection actively engage the human when close, visible, or threatening.

## [0.1.0] - 2026-12-01

### Added
- Initial experimental release: Battlefield 3 (Xbox 360) single-player campaign running natively on iOS 17+ ARM64 via static recompilation (XenonRecomp) and Vulkan → MoltenVK → Metal.
- Customizable touch controls, auto-sprint, Aim + Fire button, graphics menu (Low/Medium/High + FXAA/SMAA/TAA/MSAA), Xbox Series X controller support, and live FPS/stutter diagnostics.
