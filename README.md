# 🎸 RigMatrix — Live Stage & Studio Modular Audio/MIDI Host

**RigMatrix** is a cross-platform (macOS & Windows), ultra-low-latency modular VST3 / AudioUnit host, live performance rig manager, and real-time networked audio/MIDI engine built specifically for guitarists, multi-instrumentalists, and FOH engineers.

---

## ✨ Key Highlights

- **128 Presets × 128 Scenes Architecture:** Instant, clickless switching with startup plugin pre-warming (zero hot-loading on stage).
- **Dynamic Per-Scene Wiring:** Each Scene stores module states, bypasses, parameters, I/O gains, initial BPM, **and** exact cable routing.
- **One-Click Universal Spillover (`S/O`) & Global (`GLB`) Blocks:** Share reverbs, delays, compressors, or backing tracks across your entire Rig with automatic CPU sleep below `-90 dBFS`.
- **Low-Latency Mode (`PDC Off`) & Multi-CPU Parallel Engine:** Bypass global Plugin Delay Compensation during live performance so high-latency pitch shifters or lookahead limiters on parallel paths add **0 samples** of delay to your direct guitar signal.
- **`RGMX-NET v2.0` Built-in Stage Network:** Plug-and-play Unicast (up to 8 audio Slaves) and wired IGMP Multicast (unlimited Slaves, up to **32 channels**, `16-bit PCM` / `24-bit PCM` / `32-bit Float`), Master-controlled bidirectional Slave audio returns (`Slave -> Master`), anti-shift 8-port slice reservation, and smart sample-rate mismatch handling.
- **Deep Pedalboard & Hardware Integration:** Native bidirectional **Axe-Fx II / FAMC / MFC-101 / RJM** emulation (82 blocks with X/Y, 8 Scenes, preset names, remote tuner) alongside Standard MIDI (128 CC / 128 Scenes, custom PC mapping, Auto-Engage expression modifiers).
- **Three Integrated Views:** `GRAPH` (node canvas), `PEDALBOARD` (visual cards with HD plugin snapshots), and `LIVE VIEW` (high-visibility stage display + galvanometer chromatic tuner).

---

## 📖 Table of Contents

1. [Concert Architecture & File Management (`.rigmatrix`)](#1-concert-architecture--file-management-rigmatrix)
2. [Audio Setup, Low-Latency Mode (`PDC Off`) & Plugin Scanning](#2-audio-setup-low-latency-mode-pdc-off--plugin-scanning)
3. [Node Canvas Workspace (`GRAPH`) & Ergonomics](#3-node-canvas-workspace-graph--ergonomics)
4. [Built-in DSP & Utility Modules](#4-built-in-dsp--utility-modules)
5. [Spillover (`S/O`), Global (`GLB`) & Radio Groups](#5-spillover-so-global-glb--radio-groups)
6. [Global Click & Synchronized Backing Tracks](#6-global-click--synchronized-backing-tracks)
7. [Stage Network (`RGMX-NET v2.0`), 32-Ch Multicast & Slave Audio Return](#7-stage-network-rgmx-net-v20-32-ch-multicast--slave-audio-return)
8. [MIDI Control, FAMC (Axe-Fx II), Pedalboard & Live View](#8-midi-control-famc-axe-fx-ii-pedalboard--live-view)
9. [Universal Keyboard Shortcuts](#9-universal-keyboard-shortcuts)

---

## 1. Concert Architecture & File Management (`.rigmatrix`)

### 1.1 The `.rigmatrix` Concert File
- **All-in-One Storage:** A `.rigmatrix` file saves your entire concert—128 Presets, 128 Scenes per preset, full VST3/AU binary states, global `S/O` and `GLB` blocks, Backing Track playlists, custom MIDI mappings, and network return slot reservations.
- **Direct OS Launch:** Double-click any `.rigmatrix` file in macOS Finder or Windows Explorer to launch RigMatrix and load the concert immediately.
- **Startup Pre-Warming:** When opening a Rig, RigMatrix instantiates and prepares all configured plugins in advance with a progress bar, ensuring instantaneous, clickless preset changes during live shows.

### 1.2 Setlist Manager (`File -> Organize Presets`)
- **Drag & Drop Reordering:** Drag rows to reorder presets in your setlist while preserving internal routing and global links.
- **Copy / Paste:** Duplicates a complete preset into another slot while automatically generating fresh unique node UIDs.
- **Swap & Clear:** Swap two presets or reset a slot to empty (with confirmation).

### 1.3 Scene Recall, `Save Scene *` & Undo/Redo
- **`Scene Revert: ON` (Live Stage):** Always reloads the saved scene snapshot whenever you return to a scene.
- **`Scene Revert: OFF` (Rehearsal / Soundcheck):** Keeps live parameter and wiring adjustments in memory while navigating between scenes.
- **`Save Scene *`:** Turns orange whenever a parameter, bypass state, or cable changes. Click it to commit the scene in memory, then press `Cmd/Ctrl + S` to save the `.rigmatrix` file to disk.
- **`Undo / Redo` (`Cmd/Ctrl + Z` / `Shift + Cmd/Ctrl + Z`):** 30 undo levels on the graph (automatically cleared when switching presets).

---

## 2. Audio Setup, Low-Latency Mode (`PDC Off`) & Plugin Scanning

### 2.1 Audio & MIDI Hardware (`Preferences -> Audio / MIDI Setup`)
- **Interface & Buffer:** Select your audio interface, sample rate (`44.1` to `96 kHz`), and buffer size (`64` or `128 samples` recommended for live playing).
- **Active I/O Mask:** Enable only the physical inputs and outputs you actually use to keep `Audio Input` and `Audio Output` blocks clean.

### 2.2 Real-Time Engine Options (`Preferences` Menu)
- **`Multi-CPU Parallel Engine`:** Distributes parallel graph branches across high-priority real-time CPU cores (`P-Cores` on Apple Silicon).
- **`Low-Latency Mode (PDC Off)`:**
  - **Checked by default (Live Mode):** Disables global Plugin Delay Compensation (`PDC`) so a high-latency pitch shifter or lookahead limiter on a parallel branch adds **0 samples** of delay to your direct guitar signal.
  - **Unchecked (Studio / Phase-Lock Mode):** Measures `getLatencySamples()` across all plugins and inserts sample-accurate delay compensation lines so all parallel paths arrive phase-aligned at `Audio Output`.

### 2.3 Crash-Isolated Plugin Scanner (`Scan VST3/AU`)
- **Formats:** Supports **VST3** (macOS & Windows) and **AudioUnit (AU)** (macOS). Both formats are explicitly labeled.
- **Worker Process Isolation:** Scanning runs in a separate child process; faulty or unauthorized plugins are automatically blacklisted without crashing RigMatrix.
- **Custom Folders (`Paths...`):** Add custom plugin directories alongside system default paths.
---

## 3. Node Canvas Workspace (`GRAPH`) & Ergonomics

### 3.1 Block Anatomy & Wiring
- **Adding Modules:** Right-click anywhere on the canvas or drag and drop one or multiple items from the `Scan VST3/AU` browser.
- **Ports:**
  - **Orange ports (right edge):** Audio Outputs.
  - **Teal ports (left edge):** Audio Inputs.
  - **Yellow port (bottom edge of Noise Gate):** External Sidechain Input (`Key`).
- **Cable Operations:**
  - **Connect:** Drag from an orange output port to a teal input port (supports parallel splits and automatic summing).
  - **Repatch:** Grab either endpoint ring on an existing cable and drag it to a different port without deleting the cable.
  - **Disconnect:** Click the red `×` badge at the center of any cable.
- **Selection & Zoom:** Drag empty space to lasso-select and move multiple blocks together. `Cmd/Ctrl + Mouse Wheel` zooms from `40%` to `160%`.

### 3.2 Canvas Display & Productivity Helpers (`Canvas` Menu)
- **`Presets / Scenes Sidebar`:** Left tree view of all 128 Presets and active Scenes with drag-and-drop reordering.
- **`Telemetry & Network Sidebar`:** Right panel showing total CPU load, per-core physical CPU meters (`P-Cores` vs `E-Cores`), RAM usage, and live `TX / RX` network telemetry.
- **`Hide Unwired Audio Modules` & `Hide MIDI Modules`:** Declutter the canvas by hiding unwired audio blocks or MIDI blocks.
- **`Auto-Fit I/O Block Width`:** Dynamically expands `Audio Input` and `Audio Output` blocks to display long hardware channel or network Slave names without truncation.
- **`Global Output EQ` (`EQ` button on `Audio Output`):** Master 9-band parametric EQ at the very end of the signal chain with saved hardware profiles (*FRFR*, *Wedge*, *Studio*) independent of presets.
- **Cross-Window Cloning:** Drag the overlapping-squares icon in the top bar of any module window onto another window of the same type to clone all DSP settings, block color, and MIDI bindings.

---

## 4. Built-in DSP & Utility Modules

All built-in DSP modules are available in **Mono** and **Stereo** with 64-bit / SIMD processing and zero latency:

| Module | Description & Practical Stage Use |
| :--- | :--- |
| **Parallel Mixer** | Blends `In 1/2` (Main/Dry) and `In 3/4` (Parallel/Wet) via `Mix (0–100%)` and `Out Level (-12/+12 dB)`. Ideal for running `100% Wet` reverb/delay in parallel with an amp. |
| **Feedback / UltraFeedback Loop** | `Snd / Ret` feedback loop. *UltraFeedback* goes up to `150%` with a built-in soft `Ceiling` limiter (`-12/+12 dB`) for infinite *Freeze* pads without clipping. |
| **Noise Gate (Sidechain)** | `Threshold`, `Range`, `Attack/Hold/Release`, Sidechain `HPF/LPF`, `1.5 ms Lookahead`, and external yellow `Key` input (feed clean guitar into `Key` to gate a noisy high-gain amp cleanly). |
| **9-Band Parametric EQ** | 9 bands (`Bell`, `Low/High Shelf`, `HPF`, `LPF`, `Notch`), double-click to toggle bands, mouse-wheel `Q` control, real-time FFT spectrum analyzer. |
| **A/B Box (`Rev` mode)** | Clickless `1 -> 2` router (`Out A / Out B`) or `2 -> 1` in `Rev` mode (`In A / In B` to switch between two guitars). |
| **Matrix Mixer (`1..32 ch`)** | Dynamic routing matrix displaying connected block names/colors with individual send levels (`-60/+12 dB`) per crosspoint. |
| **FX Loop** | External hardware insert loop; automatically opens the selected physical `Send` and `Return` channels on your audio interface. |
| **MIDI Message Block** | Sends customizable lists of `PC`, `CC`, `Note`, `Pitch Bend`, `Pressure`, `Transport`, and `SysEx` messages on module activation (`ON`) and bypass (`OFF`). |

---

## 5. Spillover (`S/O`), Global (`GLB`) & Radio Groups

| Mode | Shared Across All 128 Presets? | Behavior When Bypassed (`BYP`) | Ideal Use Case |
| :--- | :---: | :--- | :--- |
| **Normal** | No (Preset-local) | Muted immediately | Amps, overdrives, wah, song-specific FX |
| **`S/O`** *(Teal)* | **Yes** (Rig-wide instance) | **Preserves reverb/delay tails** (cuts input while keeping output open until signal drops below `-90 dBFS`, then sleeps CPU) | **Reverbs & Delays** across preset/scene changes |
| **`GLB`** *(Blue)* | **Yes** (Rig-wide instance) | Muted immediately | Master compressor, Click, Backing Track |

- **Exclusive Radio Groups (`Groups`):** Create mutually exclusive groups scoped to either the **Active Preset** or **Rig Global (`S/O`)** modules. Engaging any member automatically bypasses all other members in the group.
---

## 6. Global Click & Synchronized Backing Tracks

- **`Click` (Global Rig):** Always restarts on **beat 1** when unbypassed (`BYP -> ON`) and remains locked across scene and preset switches. Includes Tap Tempo (`2` to `5` taps).
- **`Backing Track` (Stereo — Global Rig):**
  - Plays `WAV`, `AIFF`, `FLAC`, `OGG`, `MP3`, and `M4A` files with a saved concert playlist.
  - **`1-Bar Click Count-In`:** Automatically counts in one full bar of Click at the track's tempo before starting audio playback.
  - **MIDI Tempo Map (`.mid` & `Auto .MID`):** Attach a standard `.mid` file (or auto-generate one from audio transients via `Auto .MID`) to automate BPM and time-signature changes across the Master and all network Slaves.

---

## 7. Stage Network (`RGMX-NET v2.0`), 32-Ch Multicast & Slave Audio Return

Configure via **`Preferences -> Stage Network & FOH Sync`** (UDP Port `47788`):

### 7.1 Cryptographic Group Isolation & Roles
- **Band Isolation (`Band Name / SSID` + `Passphrase`):** Authenticated end-to-end via **SipHash-2-4** with ephemeral session keys. Multiple bands sharing the same LAN are completely isolated.
- **Master / Slave & FOH Mode:** One Master per band (`Master Priority 1 = highest`). Enable **`FOH / Regie Mode`** and check multiple bands (`ON`) to monitor different bands from the right sidebar (`FOH Band:`) while staying locked as a strict Slave.

### 7.2 Unicast (Default Plug & Play) vs. Multicast (`Live Stage` 32-Ch)

| Feature | Unicast *(Default)* | Multicast *(Wired `Live Stage` LAN Only)* |
| :--- | :--- | :--- |
| **Switch Requirement** | Any standard Gigabit switch or direct Ethernet cable (**100% Plug & Play**) | Managed Gigabit switch with **IGMP Snooping + IGMP Querier** enabled |
| **Audio Slave Limit** | Up to **8 simultaneous audio Slaves** | **Unlimited Slaves** (`239.255.x.y`) |
| **Audio Bus Width** | `2, 4, 6`, or `8 channels` | Up to **`32 channels`** (`2, 4, 6, 8, 16, 24`, or `32 ch`) |
| **Audio Resolution** | `16-bit PCM`, `24-bit PCM`, or `32-bit Float` | `16-bit PCM`, `24-bit PCM`, or `32-bit Float` |
| **Safety Guardrails** | Allowed on LAN (and Wi-Fi if enabled) | **Automatically blocked** on Wi-Fi and `TV / Home` profiles |

### 7.3 Smart Sample-Rate Compatibility (`SR Mismatch`)
- Every Slave advertises its hardware sample rate to the Master:
  - **Matching SR (`e.g. 48 kHz == 48 kHz`):** Teal indicator dot; receives **Audio + BPM Clock + MIDI**.
  - **Mismatched SR (`e.g. hardware locked at 44.1 kHz` against an `88.2 kHz` Master):** Displayed in **white with a red dot and `(44.1k)`** in the Master's sidebar. The Master suppresses audio to that node (freeing a Unicast audio slot) while **continuing to transmit BPM clock and all MIDI events**.

### 7.4 Master-Controlled Slave Audio Return (`Slave -> Master`)
- **Centralized Control:** From the Master's right sidebar, assign **`Ret: OFF / 2 ch / 4 ch / 6 ch / 8 ch`** to any compatible online Slave (up to **8 transmitting Slaves** simultaneously).
- **Anti-Shift Fixed 8-Port Slices:**
  - Each granted Slave reserves an immutable **8-port slice** on the Master's `Audio Input` (`[SlaveName] In 1..8`) and on the Slave's `Audio Output` (`Return Out 1..8`).
  - If a Slave disconnects (`Offline`) or is temporarily muted via `Ret: OFF` (`Not used`), **its 8 ports stay locked in place** so other musicians' cables never shift. Reconnecting Slaves automatically reclaim their slot and channel quota.
  - **`Reset Band Slots` / `Reset Return Slots`:** Appears above `Audio Input` / `Audio Output` whenever inactive (`Offline` or `Ret: OFF`) reserved slices exist, purging only inactive slices without interrupting live audio.

---

## 8. MIDI Control, FAMC (Axe-Fx II), Pedalboard & Live View

- **MIDI Sync Modes (`Audio / MIDI Setup`):**
  - **`Standard MIDI`:** 128 CCs, 128 Scenes, plus **`Rig MIDI PC Mapping`** (`File` menu) to map any incoming `PC` to any `Preset + Scene`.
  - **`Axe-Fx II Sync (FAMC / MFC-101 / RJM)`:** Full bidirectional emulation over dedicated MIDI ports (`82 blocks` with `X/Y` states, `8 Scenes`, live preset/scene name display, and remote chromatic tuner).
- **MIDI Modifiers & Auto-Engage (`Cmd/Ctrl + M`):**
  - Touch any parameter knob and press `Cmd/Ctrl + M` (`MIDI Learn`).
  - Select **`[BYPASS / AUTO-ENGAGE]`** to engage an effect automatically when an expression pedal moves (`CC >= 1`) and bypass it after **`Off Delay (ms)`** when returned to `0`.
- **Stage Views:**
  - **`GRAPH`:** Full modular routing canvas.
  - **`PEDALBOARD`:** Visual stompbox layout with HD plugin UI snapshots (`S / M / L / XL` card sizes).
  - **`LIVE VIEW` (`Cmd/Ctrl + L`):** High-contrast stage view with large Preset/Scene display, touch scene pads, and a full-screen galvanometer tuner (`TUNER`).

---

## 9. Universal Keyboard Shortcuts

*(Active globally—even when a floating third-party VST3/AU plugin window has keyboard focus).*

| Shortcut | Action |
| :--- | :--- |
| **`Cmd/Ctrl + N`** | New blank Rig (with unsaved changes check) |
| **`Cmd/Ctrl + O`** | Open `.rigmatrix` file |
| **`Cmd/Ctrl + S`** | Save active `.rigmatrix` file |
| **`Shift + Cmd/Ctrl + S`** | Save Rig As... |
| **`Cmd/Ctrl + Z`** | Undo last graph action |
| **`Shift + Cmd/Ctrl + Z`** | Redo last undone action |
| **`Cmd/Ctrl + R`** | Rename active Preset |
| **`Shift + Cmd/Ctrl + R`** | Rename active Scene |
| **`Cmd/Ctrl + L`** | Toggle **Live View** |
| **`Cmd/Ctrl + F`** | Toggle **Fullscreen** |
| **`Cmd/Ctrl + M`** | Open **MIDI Learn** for last touched parameter |
| **`Esc`** | Exit Tuner or Fullscreen mode |

---

## 🎨 10 Views for the Same Preset / Scene (`001 - Clean` / `002 - Leslie`)

| **1. GRAPH View (Node Routing & Telemetry)** | **2. PEDALBOARD View (HD Snapshots S/M/L/XL)** |
| :---: | :---: |
| ![GRAPH View](docs/screenshots/view_graph.png) | ![PEDALBOARD View](docs/screenshots/view_pedalboard.png) |
| *Free nodal wiring, global S/O & GLB blocks, MIDI, P/E-Core CPU & Stage Network* | *Rack/pedalboard view with live HD plugin snapshots and FAMC block codes* |

| **3. LIVE VIEW — Axe-Fx II / FAMC Mode (8 Scenes)** | **4. LIVE VIEW — Standard MIDI Mode (128 Scenes)** |
| :---: | :---: |
| ![Live View 8 Scenes](docs/screenshots/view_live_8.png) | ![Live View 128 Scenes](docs/screenshots/view_live_128.png) |
| *Giant stage scene grid synced to controller + galvanometer tuner* | *Direct access to up to 128 scenes per preset in Standard MIDI mode* |

---

## ☕ Support the Project

**RigMatrix** is developed by **DoudMusic** — *an app for guitarists, designed by a guitarist*.  
If RigMatrix helps you on stage or in the studio, you can support development via [PayPal](https://paypal.me/edouardbray).
