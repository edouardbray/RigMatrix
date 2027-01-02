<div align="center">

<img src="Source/RigMatrixIcon.svg" alt="RigMatrix Icon" width="112" />

# RigMatrix

**Real-time nodal VST3 / AU live performance host built for stage reliability**

[![Version](https://img.shields.io/badge/version-2.4.2-2ec4b6.svg)](changelog2.4.2.md)
[![Framework](https://img.shields.io/badge/C%2B%2B%20%2F%20JUCE-9.0.4-4ea8de.svg)](https://juce.com)
[![License](https://img.shields.io/badge/license-GPLv3-ff9f1c.svg)](LICENSE)
[![Platforms](https://img.shields.io/badge/platforms-macOS%20%7C%20Windows-8b949e.svg)](#building-from-source)

[English Manual (HTML)](docs/MANUAL_EN.html) · [English Manual (MD)](docs/MANUAL_EN.md) · [Manuel Français (HTML)](docs/MANUAL_FR.html) · [Manuel Français (MD)](docs/MANUAL_FR.md) · [Changelog](changelog2.4.2.md) · [Architecture Invariants](ARCHITECTURE_INVARIANTS.md)

</div>

---

RigMatrix is a free, open-source, dark-themed nodal audio host designed specifically for live guitarists, keyboardists, and touring rigs. It runs **VST3** and **Audio Unit** (macOS) plugins inside a lock-free, multi-core parallel audio graph with instant preset switching, hardware-grade MIDI / Axe-Fx II foot controller integration, a synced 6-track A/B/C/D looper, an intelligent backing-track engine, and low-latency UDP stage networking.

> [!NOTE]
> **Documentation available inside the app:** RigMatrix embeds the complete illustrated French and English manuals directly in the binary via `WebBrowserComponent` (with automatic external-browser fallback).

---

## Key Highlights

- **128 Presets × 128 Scenes (`.rigmatrix`):** All plugins referenced by a concert are pre-warmed at startup so switching presets on stage avoids disk reloads and dropouts. Retired third-party plugins are pooled (`ownerPreset = -999`) for safe recycling rather than hot-unloading during a show.
- **Global Blocks (`S/O` & `GLB`):** Share heavy plugins (e.g., reverbs, delays, amp sims, loopers) across the entire Rig. Global states are stored **once** in `<RIG_GLOBAL>` to keep `.rigmatrix` files compact. Spillover (`S/O`) blocks trail naturally and sleep below `-90 dBFS`.
- **Lock-Free Parallel Engine (`ParallelWaveProcessor`):** Multi-core P-core-friendly worker pool (`RealtimeWorkerPool`) with strict zero-allocation, zero-blocking-lock `processBlock()`. Runs in **Low-Latency Mode** (`PDC Off` by default for live play), with optional dynamic PDC.
- **3 Stage Views with Persistence:** Switch between **GRAPH**, **PEDALBOARD**, and **LIVE VIEW** (with `SCENES` / `LOOPER` tabs). The active view mode is persisted per `.rigmatrix`, and **Canvas → Start on Last Preset / Scene** patches only the header pointers cleanly on exit.
- **21 Built-In Real-Time DSP & Utility Modules:** Mixers, feedback/ultrafeedback loops, sidechain noise gates, 9-band parametric EQ, A/B router, pan box, 1–32 ch matrix mixer, hardware FX loops, MIDI message blocks, global click, backing track player, and `LOOPER6`.
- **Synchronized `LOOPER6` (6 Tracks × 4 Sections `A/B/C/D`):** Stereo Mix or 12-channel Multi-Out routing, `Mono In` duplication, `Auto Pocket` groove-preserving quantization, automatic `WSOLA` keep-pitch time-stretching on BPM changes, optional anti-scratch `Auto-Rec` (`Beat 1` / `+ Pickup`), soft-takeover exposed `Volume` / `Pan`, and `"LPR6" → "LPR9"` backward-compatible state.
- **Smart `BackingTrack` Engine:** Seamless `Loop` mode (4 ms crossfade), sample-exact `A/B/C/D` section sync with `LOOPER6`, streaming **SuperFlux FFT + time-varying Ellis (2007) Dynamic Programming** automatic `.mid` tempo-map generation, exact TPQ `÷2`/`×2` scaling, permanent `Beat 1: [-1] [+1]` downbeat shifting, and exposed MIDI transport triggers (`Prev`, `Next`, `Play / Pause`, `Stop`).
- **Stage Network & FOH Sync (`StageNetworkSync.h`):** Low-latency audio + BPM clock + MIDI over UDP. Supports plug-and-play **Unicast** (up to 8 Slaves) and **Multicast IGMP** (up to 32 ch, 16/24/32-bit float), `SipHash-2-4` band isolation, `Live Stage` / `TV` / `Home CPL` jitter profiles, fixed 8-port Slave→Master return slices, and multi-band FOH Slave mode.
- **MIDI & Bidirectional Axe-Fx II / FAMC Sync:** Standard MIDI mode (128 CC / 128 scenes + `PCMAP`) plus hardware-calibrated Axe-Fx II SysEx sync (FAMC Liquid Foot+, MFC-101, RJM) with X/Y block states, scene names, remote tuner display, dedicated SysEx ports, and optional `Link to Block (FAMC)` wiring followers for `MIDI Message Blocks`.

---

## Screenshots

### Graph View (Nodal Audio & MIDI Canvas)
![RigMatrix Graph View](docs/screenshots/view_graph.png)

### Pedalboard View
![RigMatrix Pedalboard View](docs/screenshots/view_pedalboard.png)

### Live View (8-Scene & 128-Scene Stage Layouts)
![RigMatrix Live View (8 Scenes)](docs/screenshots/view_live_8.png)
![RigMatrix Live View (128 Scenes)](docs/screenshots/view_live_128.png)

---

## Visual Architecture & Manuals

### Quickstart Signal Flow
![RigMatrix Quickstart First Rig](docs/assets/quickstart_first_rig.svg)

### Concert Hierarchy (128 Presets × 128 Scenes + `<RIG_GLOBAL>`)
![RigMatrix Architecture Hierarchy](docs/assets/arch_hierarchy.svg)

### Unified Clock, Time Signatures & BPM Hierarchy
![RigMatrix BPM Hierarchy](docs/assets/bpm_hierarchy.svg)

### `LOOPER6` Studio (6 Tracks × 4 Sections + WSOLA + `Auto-Rec`)
![RigMatrix LOOPER6 Studio](docs/assets/looper6_studio.svg)

### Stage Network & FOH Audio Routing
![RigMatrix Network Audio Routing](docs/assets/network_audio_routing.svg)

### Axe-Fx II / FAMC Liquid Foot+ Wiring
![RigMatrix Fractal FAMC Wiring](docs/assets/fractal_famc_wiring.svg)

---

## Built-In Modules (21)

| Category | Modules |
| :--- | :--- |
| **Utility / Routing** | Mono & Stereo Parallel Mixer, Mono & Stereo Feedback Loop, Mono & Stereo UltraFeedback Loop, Mono & Stereo A/B Box (Router), PanBox (Mono → Stereo), Mono & Stereo Matrix Mixer (1–32 ch) |
| **Dynamics** | Mono & Stereo Noise Gate (with Sidechain Key input & 1.5 ms lookahead) |
| **EQ / Utility** | Mono & Stereo 9-Band Parametric EQ (with Global Output EQ & hardware profiles) |
| **Hardware I/O** | Mono & Stereo FX Loop |
| **MIDI Control** | MIDI Message Block (ON/OFF command lists + optional FAMC master-block link) |
| **Timing / Utility** | Click (Metronome Mono, publishes time signature to `MasterTempoEngine`) |
| **Playback / Backing** | Backing Track (Stereo, playlist, `Loop`, `A/B/C/D` sync, `Auto .MID` tempo map, MIDI triggers) |
| **Looping / Live** | `LOOPER6` (6-Track A/B/C/D Looper, `Auto Pocket`, `WSOLA`, `Auto-Rec`, 12-ch Multi-Out) |

---

## Default Reserved System CCs (MIDI Channel 1)

| Function | Default CC |
| :--- | :---: |
| Tuner | `CC 15` |
| Save Scene | `CC 16` |
| Save Preset + Rig | `CC 17` |
| Revert All Scenes & Globals | `CC 18` |
| Tap Tempo (2–5 taps) | `CC 36` |

> `LOOPER6` defaults to **MIDI Channel 16** (`CC 100..103` for Sections `A–D`, `CC 104..127` for Tracks `1–6`) and warns on Rig load if another assignment shares that channel.

---

## Building from Source

### Prerequisites
- **JUCE 9.0.4** (fetched automatically by CMake when no local copy is detected, or configured via `RigMatrix.jucer` pointing to `../../Downloads/JUCE/modules`).
- **macOS:** Xcode (full installation, not just Command Line Tools) + optional Projucer (`/Applications/JUCE/Projucer.app`).
- **Windows:** Visual Studio 2022/2026 (`CMake` or `Builds/VisualStudio2026/`).

### CMake (Cross-Platform — Recommended for CI & Releases)
```bash
# macOS (Universal arm64 + x86_64)
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"
cmake --build build --config Release --target RigMatrix --parallel

# Windows x64 (with ASIO support via JUCE 9.0.4 bundled GPLv3 headers)
cmake -B build -A x64 -DRIGMATRIX_ENABLE_ASIO=ON
cmake --build build --config Release --target RigMatrix --parallel
```

### Automated GitHub Actions Releases
Pushing a version tag (`v*`, e.g., `git tag v2.4.2 && git push origin v2.4.2`) triggers [`.github/workflows/release.yml`](.github/workflows/release.yml), which builds and publishes:
- **`RigMatrix-v<version>-macOS-Universal.dmg`** (`arm64` + `x86_64`, ad-hoc signed)
- **`RigMatrix-v<version>-Windows-x64.zip`** (`ASIO` + `WASAPI` + `VST3`, static CRT)
- Release notes automatically pulled from `changelog<version>.md`.

### macOS (`xcodebuild` Release)
```bash
/Applications/Xcode.app/Contents/Developer/usr/bin/xcodebuild \
  -project Builds/MacOSX/RigMatrix.xcodeproj \
  -scheme "RigMatrix - App" \
  -configuration Release \
  -derivedDataPath Builds/MacOSX/DerivedData \
  build
```

The built application bundle is output to `Builds/MacOSX/build/Release/RigMatrix.app`.

### Windows (Visual Studio 2026)
1. Open `Builds/VisualStudio2026/RigMatrix.sln` in Visual Studio 2026.
2. Select configuration **Release | x64**.
3. Build the **RigMatrix_App** target.

### Regenerating Project Files (after adding sources/assets)
```bash
/Applications/JUCE/Projucer.app/Contents/MacOS/Projucer --resave RigMatrix.jucer
```

---

## Repository Guide

- [`Source/`](Source/) — All C++ / Objective-C++ DSP, networking, MIDI, and UI sources (documented with English headers and docstrings).
- [`docs/`](docs/) — Complete illustrated manuals (`MANUAL_EN`, `MANUAL_FR` in Markdown and embedded HTML), SVG diagrams (`docs/assets/`), and UI screenshots (`docs/screenshots/`).
- [`RFC-RGMX-001.txt`](RFC-RGMX-001.txt) & [`rgmx_wire_format.h`](rgmx_wire_format.h) — Open `RGMX-NET` stage network wire-format specification and C header.
- [`ARCHITECTURE_INVARIANTS.md`](ARCHITECTURE_INVARIANTS.md) — Critical design invariants for scenes, `<RIG_GLOBAL>`, plugin pooling, Stage Network, FAMC SysEx, and `LOOPER6`.
- [`changelog2.4.2.md`](changelog2.4.2.md) — Unified release notes for v2.4.2.
- [`CMakeLists.txt`](CMakeLists.txt) — Cross-platform CMake build (macOS Universal & Windows x64 with ASIO).
- [`.github/workflows/release.yml`](.github/workflows/release.yml) — Automated dual-platform GitHub Release workflow.
- [`CONTRIBUTING.md`](CONTRIBUTING.md) — Engineering rules, real-time constraints, and PR checklist.
- [`LICENSE`](LICENSE) — GNU General Public License v3.0.

---

## Contributing

Contributions are welcome! Please read [CONTRIBUTING.md](CONTRIBUTING.md) and [ARCHITECTURE_INVARIANTS.md](ARCHITECTURE_INVARIANTS.md) carefully before submitting a pull request—especially regarding lock-free audio processing, `.rigmatrix` backward compatibility, and hardware-calibrated FAMC SysEx behavior.

> [!IMPORTANT]
> **Contributor License Agreement (CLA):** RigMatrix is currently published under the GPLv3, **but Edouard Bray (`DoudMusic`) reserves the right to relicense or transfer the entire project (including accepted contributions) under any other license—open-source or proprietary/commercial—in the future.** Accepted contributors are credited in the contributors list. By submitting a Pull Request, you agree to the full CLA terms in [CONTRIBUTING.md (Section 7)](CONTRIBUTING.md#7-contributor-license-agreement-cla).

## License

RigMatrix is released under the **GNU General Public License v3.0 (GPLv3)** — see [LICENSE](LICENSE) for full terms. This matches the open-source license requirements of the JUCE 9 framework and the GPLv3-licensed Steinberg ASIO SDK headers bundled with JUCE 9 (ASIO is a trademark of Steinberg Media Technologies GmbH).
