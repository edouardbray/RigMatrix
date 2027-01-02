# RigMatrix User Manual — v2.3.3.12

> Real-time nodal audio host for live stage and studio (VST3 / AU on macOS, VST3 on Windows).  
> *French version: [MANUAL_FR.md](MANUAL_FR.md) • HTML versions: [MANUAL_EN.html](MANUAL_EN.html) / [MANUAL_FR.html](MANUAL_FR.html)*

---

## Table of Contents

1. [Quick Start — Your First Sound in 3 Minutes](#chapter-1--quick-start--your-first-sound-in-3-minutes)
2. [Rig / Preset / Scene Architecture, Global Blocks (`GLB` vs `S/O`) & Radio Groups](#chapter-2--rig--preset--scene-architecture-global-blocks-glb-vs-so--radio-groups)
3. [BPM Hierarchy, Time Signature & Global `Click`](#chapter-3--bpm-hierarchy-time-signature--global-click)
4. [Node Canvas, Cross-Window Cloning, `Global Output EQ`, `Pedalboard` & `Live View` (`SCENES` / `LOOPER`)](#chapter-4--node-canvas-cross-window-cloning-global-output-eq-pedalboard--live-view-scenes--looper)
5. [`LOOPER6` — The 6-Track × 4-Section (`A/B/C/D`) Live & Composition Looper](#chapter-5--looper6--the-6-track--4-section-abcd-live--composition-looper)
6. [Guide to the 20 Other Built-in RigMatrix Modules](#chapter-6--guide-to-the-20-other-built-in-rigmatrix-modules)
7. [`Stage Network & FOH Sync`](#chapter-7--stage-network--foh-sync)
8. [MIDI Assignments, Fractal SysEx Protocol (FAMC / MFC-101 / RJM), `MIDI Message Blocks` & Shortcuts](#chapter-8--midi-assignments-fractal-sysex-protocol-famc--mfc-101--rjm-midi-message-blocks--shortcuts)

---

## Chapter 1 — Quick Start: Your First Sound in 3 Minutes

![Quick Start — First Rig](assets/quickstart_first_rig.svg)

### 1.1 Audio setup and plugin scanning
1. Open **`Preferences → Audio / MIDI Setup...`**.
   - Select your audio interface, sample rate (**44.1 to 96 kHz**), and a **64 or 128-sample** buffer for live playing.
   - Enable only active physical inputs/outputs to keep the canvas clean.
2. Check engine options under **`Preferences`**:
   - **`Multi-CPU Parallel Engine`**: distributes parallel graph branches across high-priority real-time CPU cores (P-Cores).
   - **`Low-Latency Mode (PDC Off)`**: checked by default for live stage use. Disables global plugin delay compensation so a pitch shifter or lookahead limiter on a parallel branch adds **0 samples** of latency to your direct guitar signal. Uncheck in studio mode to phase-align all parallel branches to the exact sample.
3. Scan plugins via **`Scan VST3/AU`** (click **`Paths...`** to add custom folders). Scanning runs inside a crash-isolated child process with automatic blacklisting of faulty plugins. Both **VST3** and **AU** formats are displayed explicitly.

### 1.2 Wiring your first Preset and two Scenes
1. **Right-click** the canvas (or drag & drop from **`Scan VST3/AU`**) to add:
   - a VST3/AU preamp or amp plugin,
   - a Cabinet / IR Loader.
2. Draw the cables:
   - **`Audio Input` (`In 1`)** → amp input,
   - amp output → Cabinet IR input,
   - Cabinet IR **`L/R`** outputs → **`Audio Output` (`Out 1 / Out 2`)**.
3. Dial in your **Clean** tone, then click **`Save Scene *`** (lights up orange whenever a parameter, bypass, or cable changes) to commit **Scene 1**.
4. Switch to **Scene 2**, switch the amp to **Solo / Lead**, add a Boost or Delay if desired, and click **`Save Scene *`** again.
5. Save the full concert with **`Cmd/Ctrl + S`** (`File → Save Rig`) as a **`.rigmatrix`** file.

> **Tip:** Double-click any `.rigmatrix` file in Finder (macOS) or Explorer (Windows) to launch RigMatrix and load the concert immediately. All configured plugins are pre-warmed at startup so live preset switching is instantaneous and clickless.

### 1.3 Session resume & view persistence
- **`Canvas → Start on Last Preset / Scene`** *(unchecked by default)*:
  - When enabled, RigMatrix automatically reopens your `.rigmatrix` file on the **last active Preset and Scene**.
  - On exit (or before opening/creating another Rig), RigMatrix performs a **surgical header patch** on only the `<MATRIX_CORE ...>` opening tag to update `lastPreset` and `lastScene` — **never saving unsaved plugin, wiring, or scene edits** (atomic write via `TemporaryFile`).
  - If you just saved via `Save Rig`, no extra disk write occurs.
- **View state saved inside `.rigmatrix`:**
  - The file also persists the active main view (`mainViewMode`: **`GRAPH`**, **`PEDALBOARD`**, or **`LIVE VIEW`**) and the active `LIVE VIEW` tab (`liveViewLooperTab`: **`SCENES`** or **`LOOPER`**).
  - Older `.rigmatrix` files remain 100% backward compatible (defaulting to `GRAPH` / `SCENES` / Preset `000` Scene `1`).

---

## Chapter 2 — Rig / Preset / Scene Architecture, Global Blocks (`GLB` vs `S/O`) & Radio Groups

![Rig / Preset / Scene Hierarchy & Radio Groups](assets/arch_hierarchy.svg)

### 2.1 The 3 levels of a `.rigmatrix` concert

| Level | Scope | Main Contents |
| :--- | :--- | :--- |
| **1. Rig (`.rigmatrix`)** | Entire concert | 128 Presets (`000..127`), shared `<RIG_GLOBAL>` pool (**`S/O`** and **`GLB`** blocks instantiated once in RAM and on disk), **`Rig Global Groups`**, PC Mapping (`PCMAP`), network settings, and view state (`mainViewMode`, `liveViewLooperTab`, `lastPreset`, `lastScene`). |
| **2. Preset (`000..127`)** | One song / setup | Local VST3/AU & built-in module pool, **`Preset Groups`**, `MIDI Modifiers`, **`Pedalboard`** cards, and 128 Scenes. |
| **3. Scene (`1..128`)** | One section (Intro, Verse, Solo…) | **Per-scene nodal wiring** (independent topology), `Active / Bypass` state of local and global blocks, In/Out gains, initial scene BPM (`40..300`, `0` = unassigned), and local plugin binary snapshots. |

- **Setlist Manager (`File → Organize Presets (Copy / Swap / Move)...`):** drag & drop rows to reorder, `Copy/Paste` (clones with fresh unique UIDs), `Swap` two presets, or `Clear` a slot with confirmation.
- **`Scene Revert` (`Preferences → Audio / MIDI Setup...`):**
  - **`Scene Revert: ON (Reload saved scene)`** *(live stage)*: always reloads the saved scene snapshot when returning to a scene.
  - **`Scene Revert: OFF (Keep live edits)`** *(rehearsal / soundcheck)*: keeps live tweaks while navigating between scenes.
  - The **`Revert All`** system CC (`CC 18` by default) clears temporary live edits **and** restores the saved binary state of all global blocks (`S/O` / `GLB`), flashing `"Scenes Reverted!"`.
- **Undo / Redo (`Cmd/Ctrl + Z` / `Cmd/Ctrl + Shift + Z`):** 30 graph undo levels (automatically cleared on preset switch).

### 2.2 Global Blocks: `S/O` (Spillover) vs `GLB` (Global Only)

Promoting a module to Global assigns a `globalSpilloverId` (`1..99`): it is serialized **once** inside `<RIG_GLOBAL>` (keeping `.rigmatrix` files compact) and shared across all 128 presets.

- **`S/O` — Spillover (teal badge):**
  - Ideal for **Delays, Reverbs, and tail-bearing effects**.
  - When bypassed, silence feeds the processor while dry audio passes cleanly (`spillBuf`), allowing tails to decay naturally.
  - Once output level stays below **`-90 dBFS`** (`< 0.0000316`) for ~500 ms (`24,000` samples @ 48 kHz), the engine puts the block into **CPU sleep** (except **`LOOPER6`**, which stays continuously clocked).
- **`GLB` — Global Only (blue badge):**
  - Ideal for **master compressors, `Click`, `BackingTrack`, or global EQ**.
  - Shared across all 128 presets, but cuts immediately on bypass (no tail spillover or `-90 dBFS` sleep).

### 2.3 Radio Groups (`Rig Global Groups` vs `Preset Groups`)

Groups enforce **mutually exclusive (radio) switching**: engaging one member automatically bypasses every other member in the group (including linked CC / FAMC partners).

The **`Groups`** window provides two scopes via its `Scope` dropdown:
1. **`Scope: Rig Global Groups (S/O Modules)`** — concert-wide scope containing only global blocks (`[S/O #<id>]`).
2. **`Scope: Preset Groups (Active Preset)`** — preset-local scope allowing you to combine **local** AND **global `[S/O]`** blocks.

Each group can be renamed freely (e.g., *"Main Delays"*, *"Lead Drives"*).

#### Concrete 3-module example (overlapping `Rig Group` + `Preset Group`)
- **2 global `S/O` delays** (*Delay 1 — Digital* `[S/O #1]` and *Delay 2 — Tape* `[S/O #2]`) belong to a **`Rig Global Group`** *"Main Delays"*: mutually exclusive across all **128 presets**.
- Inside Preset **`004 Lead`**, you add a **3rd local delay** (*Delay 3 — Shimmer*) and create a **`Preset Group`** containing *Delay 2* (`[S/O #2]`) and *Delay 3* (`[LOCAL]`).
- Result: in `004 Lead`, engaging *Delay 3* automatically bypasses *Delay 2* (via the `Preset Group`), while *Delay 1* and *Delay 2* remain mutually exclusive everywhere else (via the `Rig Global Group`).

---

## Chapter 3 — BPM Hierarchy, Time Signature & Global `Click`

![BPM & Time Signature Hierarchy](assets/bpm_hierarchy.svg)

### 3.1 Exact priority order in `MasterTempoEngine`

`MasterTempoEngine` is the single lock-free tempo clock (BPM clamped **`40.0 – 300.0`**, continuous `ppqPosition`, signature `timeSigNum` / `2^timeSigDen`):

1. **Stage Network Master (LAN)** — when running as a synced **Slave** (`isSyncedToMaster`), the network BPM overrides local tempo and locks `Click` (`externalClockLocked = true`).
2. **`BackingTrack` playing with Tempo Map (`.mid` / `Auto .MID`)** — sets `isDrivenByTrack = true` and drives `ppqPosition`, `bpm`, and time signature from MIDI meta events.
3. **`BackingTrack` playing in Manual BPM mode** — sets `isDrivenByTrack = true` and drives `ppqPosition`, `bpm`, and manual track signature.
4. **Standalone mode (`!isDrivenByTrack`):**
   - **Scene initial BPM** (`40..300`, `0` = unassigned): applied on scene recall and snaps `ppqPosition` to the next beat (`floor(ppq) + 1.0`).
   - **`Tap Tempo`** (`2–5 taps` configurable, `1500 ms` timeout, `180 ms` min interval, **±12%** median outlier filter): takes priority over incoming MIDI Clock for `1500 ms`.
   - **Incoming `MIDI Clock` (24 PPQN)**: smoothed (`0.85 * old + 0.15 * instant`) within `40–300 BPM`.

### 3.2 Synchronized consumers
- **Global `Click`** (publishes its time signature when `!isDrivenByTrack`),
- **`LOOPER6`** (bar-locked grid driven by `ppqPosition` + automatic WSOLA Keep-Pitch),
- **`AudioPlayHead`** (fed to VST3/AU plugins for synced delays, tremolos, arpeggiators, modulations),
- **`MIDI Clock Out` (24 PPQN)** (external pedals and drum machines),
- **Stage Network `Slaves`** (BPM, beat index, and MIDI maintained even during *SR Mismatch*).

### 3.3 Global `Click` module (mono)
- **Clean downbeat:** always restarts on beat 1 when unbypassed (`BYP → ON`) and continues seamlessly across scenes.
- **Parameters:**
  - `Beats/Bar` (`1..32`, default `4`) & `Beat Unit` (`1` whole, `2` half, `4` quarter *(default)*, `8` eighth, `16` sixteenth),
  - `Timbre`: `Soft Sine`, `Woodblock` *(default)*, `Cowbell`,
  - `Normal Freq` / `Accent Freq` (`250 – 3500 Hz`, defaults `800 Hz` / `1600 Hz`),
  - `Normal Vol` (`-6.0 dB`), `Accent Vol` (`0.0 dB`), `Master Vol` (`-6.0 dB`, range `-60..+6 dB`, `<= -59.9` = mute).
- **Network Slave mode:** locks signature boxes and tracks the Master's beat serial with zero drift.

---

## Chapter 4 — Node Canvas, Cross-Window Cloning, `Global Output EQ`, `Pedalboard` & `Live View` (`SCENES` / `LOOPER`)

### 4.1 Canvas ergonomics (`GRAPH`)
- **Block anatomy:** **teal** ports (left) = Audio Inputs; **orange** ports (right) = Audio Outputs; **yellow** port (bottom of `Noise Gate`) = *Sidechain Key*; red X = remove (retired to anti-crash memory pool).
- **Wiring & repatching:** drag from an output to an input. Grab either **endpoint ring** of a cable to repatch it without cutting, or click the center **red X** to disconnect.
- **Lasso & Zoom:** drag empty space to select and move multiple blocks. **`Cmd/Ctrl + Wheel`** zooms (**40% to 160%**).
- **`Canvas` menu:**
  - `Presets / Scenes Sidebar`, `Telemetry & Network Sidebar`,
  - `Hide Unwired Audio Modules`, `Hide MIDI Modules`,
  - `Auto-Fit I/O Block Width`,
  - `Start on Last Preset / Scene`,
  - `Live View` (`Cmd/Ctrl + L`), `Fullscreen` (`Cmd/Ctrl + F`).

### 4.2 Cross-window cloning & `Global Output EQ`
- **Cross-window cloning:** drag the **overlapping-squares icon** (top bar of a module window) onto another window of the same type to clone DSP settings, block color, and MIDI assignments.
- **`Global Output EQ`:** click the **`EQ`** button on **`Audio Output`** to open the master 9-band EQ independent of presets, complete with saved hardware profiles (e.g., *FRFR*, *Wedge*, *Studio*, persisted in `RigMatrix_Hardware.xml`).

### 4.3 `PEDALBOARD` view
- Main view mode `1`: displays per-preset pinned plugins and modules as HD cards with bypass toggle and editor launch.
- **`+ Pedals...`** button pins/unpins modules (excluding `Audio Input/Output`).
- Card size presets **`S` / `M` / `L` / `XL`** (`160`, `220`, `290`, `370 px`, persisted in hardware prefs).

### 4.4 `LIVE VIEW` (`Cmd/Ctrl + L`) — `SCENES` & `LOOPER` tabs
- Header bar: `<` / `>` Preset buttons, active Preset/Scene names, **`CPU: X.X %`**, compact galvanometer tuner, and **`SCENES`** / **`LOOPER`** tab buttons.
- **`SCENES` tab *(default)*:** 4-column scrollable pad grid (8 scenes in `FAMC`, up to 128 in `Standard MIDI`).
- **`LOOPER` tab:** embeds a dedicated **fullscreen `LOOPER6` editor** without conflicting with any floating `LOOPER6` window in the graph. If no `LOOPER6` module exists in the Rig, displays *"No LOOPER6 module in current Rig — add one in Patch Editor"*. The active tab is saved in `.rigmatrix`.
- **Fullscreen Tuner (`TUNER` / `Esc`):** engaging the tuner mutes output (`tunerMuteActive`) and expands the galvanometer fullscreen inside `LIVE VIEW` (outside `LIVE VIEW`, opens a floating tuner window). Pressing **`Esc`** exits the tuner and **immediately restores** the active `SCENES` or `LOOPER` tab.

---

## Chapter 5 — `LOOPER6`: The 6-Track × 4-Section (`A/B/C/D`) Live & Composition Looper

![LOOPER6 — 6 Colored Tracks × 4 Sections, Master Grid & Auto-Rec](assets/looper6_studio.svg)

`LOOPER6` is a real-time, **lock-free** multi-track stage looper: **6 independent stereo tracks × 4 sections (`A`, `B`, `C`, `D`) = 24 stereo loop slots** (up to 32 bars / 64 s per slot if ≥ 16 GB RAM, else 32 s).

### 5.1 The 6 independent tracks & color coding
Each track has a dedicated color (top accent bar, border, title, LED, mini playhead, and main waveform):

| Track | Color | Hex | Default CCs (`SEL / REC / DEL / PLAY`) | `Audio out` Pair (Multi-Out) |
| :--- | :--- | :--- | :--- | :--- |
| **`TRK 1`** | Turquoise | `#2ec4b6` | `CC 104 / 105 / 106 / 107` | `1-2` |
| **`TRK 2`** | Sky Blue | `#4ea8de` | `CC 108 / 109 / 110 / 111` | `3-4` |
| **`TRK 3`** | Orange | `#ff9f1c` | `CC 112 / 113 / 114 / 115` | `5-6` |
| **`TRK 4`** | Gold | `#e9c46a` | `CC 116 / 117 / 118 / 119` | `7-8` |
| **`TRK 5`** | Purple | `#9b5de5` | `CC 120 / 121 / 122 / 123` | `9-10` |
| **`TRK 6`** | Coral Pink | `#f15bb5` | `CC 124 / 125 / 126 / 127` | `11-12` |

- **Mini playhead per strip:** located right under the track title. It **keeps advancing silently even when `STOP`ped** (phantom advance) so the longest track continuously anchors the bar grid and phase reference.
- **Per-track buttons:**
  - **`SEL`**: selects the track (waveform focus + target for `Selected Track Volume` & `Selected Track Pan`). Pressing `REC` automatically selects the track.
  - **`REC`** *(dynamic labels: `REC`, `REC...`, `ARM`, `WAIT...`, `OVD?`, `OVD`)*: bar-synced record / overdub with 5 ms crossfades.
  - **`DEL`** *(dynamic labels: `DEL`, `DEL?`, `CNCL`, `UNDO`)*: cancels active record (`CNCL`), restores previous take (`UNDO`), or arms **bar-end delete** with 5 ms fade-out (`DEL?`) — **double-tap < 300 ms** for immediate delete.
  - **`PLAY / STOP`** *(dynamic labels: `PLAY`, `PLAY?`, `STOP`, `STOP?`)*:
    - *Single tap*: arms stop (5 ms fade-out at the next loop wrap).
    - *Double-tap (`< 300 ms`)*: immediate emergency stop (5 ms fade-out).
    - *Resume (`PLAY`)*: phase-locked to the longest track (or current Click bar if no other loop exists).
- **`Start Sync`:** **`Instant`** *(default, immediate phase-locked resume)* or **`Next Bar`** *(waits for next bar boundary)*.
- **`Mono In`** *(on by default)*: duplicates Input 1 to `L` and `R` for mono guitar rigs.
- **`Multi-Out (12ch)` & `Audio out`:** Stereo Mix *(default)* routes all tracks to `Out 1-2`. Enabling `Multi-Out (12ch)` exposes labeled ports `1L/1R`–`6L/6R` in the graph and unlocks each track's **`Audio out`** selector (`1-2`, `3-4`, `5-6`, `7-8`, `9-10`, `11-12`; multiple tracks may share a pair).
- **`Selected Track Volume` (`selTrkVol`) & `Selected Track Pan` (`selTrkPan`):** a single MIDI-assignable parameter each, targeting only the `SEL` track with **soft-takeover** and an **orange pickup dot** (threshold `±0.04`).
- **Continuous `BYP`:** bypassing `LOOPER6` smoothly mutes its output over **5 ms** while keeping clock, playheads, `A/B/C/D` switches, and pre-capture running (never enters CPU sleep, even in `S/O`).

### 5.2 The 4 Global Sections (`A`, `B`, `C`, `D`) & per-slot Overdub
- Switching **`A`**, **`B`**, **`C`**, **`D`** (`CC 100..103` default) blinks until the current loop finishes, then switches all 6 tracks **and** `BackingTrack` (in `Loop` mode) **on the exact same sample** via `SectionSyncBus`.
- **Next-section `REC` pre-arm (`A → B`):** pressing `REC` while a section switch is pending arms the track to start recording on sample 0 of the incoming section (`B`) without affecting the outgoing section (`A`). Press `DEL` (`CNCL`) to cancel.
- **Unlimited Overdub (`OVD`) + `UNDO` per slot:** every `(Track 1..6, Section A..D)` slot retains its pre-overdub (or pre-quantized) Undo buffer. *Note: overdub is blocked while WSOLA is time-stretching (`|BPM − recBPM| ≥ 0.05`) to protect loop alignment.*

### 5.3 Main display: Overlaid waveform & Master Grid
- The longest loop in the active section acts as the **Master Grid reference (`[Ref: TRK X]`)**.
- It renders **as a translucent watermark** across 100% width (even when the selected track is empty!) with vertical bar lines and bar numbers (`1`, `2`, `3`…).
- The selected track renders **at true proportional scale** (e.g., a 2-bar loop spans 50% of a 4-bar master loop) with a **dual synchronized playhead**.

### 5.4 Quantization, `Auto Pocket` & WSOLA Keep-Pitch
- **Quantization:** `Off` (100% free), `Bar Only` *(default: snaps start/end to bar)*, `1/8`, `1/16`.
- **`Strength` (`0–100%`, default `75%`)** & **`Auto Pocket`** *(on by default)*:
  - Background **HPF > 1.8 kHz** onset detector computes the player's **median timing offset**.
  - A **±18 ms deadzone** around that pocket preserves laid-back groove; only genuinely off-grid attacks are nudged at zero-crossings with 5 ms crossfades. Raw takes remain available via **`UNDO`**.
- **Automatic WSOLA Keep-Pitch:** whenever Rig BPM changes (`|BPM − recordedBpm| ≥ 0.05`, rate `0.5×–2.0×`), loops stay locked to the Click **with zero pitch shift**: exact complementary Hann window (`wB = 1.0 − wA`), **`64 ms`** grain, **`32 ms`** hop, **`±13 ms`** phase search (`16 ms` correlation, stride `4`). At matching BPM, playback is direct bit-for-bit (zero CPU overhead).

### 5.5 Audio-triggered `Auto-Rec` (`Beat 1` vs `+ Pickup` Anacrusis)
- **Off by default** (`Auto-Rec`) so existing workflow stays unchanged until explicitly enabled.
- **Triple anti-scrape protection:** 1st-order **`120 Hz – 2.5 kHz`** bandpass + 5 ms envelope + **`45 ms` hold** above threshold (`-55.0` to `-10.0 dB`, default **`-32.0 dB`**, `0.7×` hysteresis) — ignores pick clicks and left-hand noise on high-gain tones. Green signal LED + **`WAIT...`** button label while armed.
- **Continuous `4.0 s` ring buffer:**
  - **`Beat 1`**: attacks in the first half of a bar rewind cleanly to Beat 1 (zero empty bar); attacks in the second half wait for the next Beat 1.
  - **`+ Pickup` (Anacrusis)**: attacks in the second half of a bar capture only the pickup, start the main loop cleanly on Beat 1, and **place the pickup automatically at the end of the loop** (up to half a bar).

### 5.6 Dedicated MIDI channel & conflict detection
- **Default MIDI channel: `MIDI Ch 16`** (`1..16`, no `Omni` — RigMatrix's reserved **System Channel** is automatically excluded).
- **Load-time conflict warning:** if a `LOOPER6` shares its MIDI channel with modifiers, bypass CCs, or `PCMAP`, a native alert recommends switching to an unused channel.
- **All 28 default CCs (user-remappable via `MIDI Map`, triggers on `CC >= 64`):**
  - `CC 100` → **`A`**, `CC 101` → **`B`**, `CC 102` → **`C`**, `CC 103` → **`D`**
  - `CC 104..107` → `TRK 1` (`SEL / REC / DEL / PLAY`)
  - `CC 108..111` → `TRK 2` (`SEL / REC / DEL / PLAY`)
  - `CC 112..115` → `TRK 3` (`SEL / REC / DEL / PLAY`)
  - `CC 116..119` → `TRK 4` (`SEL / REC / DEL / PLAY`)
  - `CC 120..123` → `TRK 5` (`SEL / REC / DEL / PLAY`)
  - `CC 124..127` → `TRK 6` (`SEL / REC / DEL / PLAY`)

---

## Chapter 6 — Guide to the 20 Other Built-in RigMatrix Modules

RigMatrix includes **21 built-in modules** (`Doud / RigMatrix` in `Scan VST3/AU`: `LOOPER6` from Chapter 5 + the 20 mono/stereo variants below):

| Module (Mono / Stereo) | Purpose & Exact Parameters | Typical Setting |
| :--- | :--- | :--- |
| **`Backing Track (Stereo)`** | Playlist player (`WAV, AIFF, FLAC, OGG, MP3, M4A`). `Output Gain` (`-60..+12 dB`), `Stop at Track End` *(default ON)*, **`Loop`** mode (RAM preload `≤ 5 min`, **`4 ms`** micro-crossfade), unique **`A/B/C/D`** tags, **`Auto A-D`** (maps first 4 entries), **`1-Bar Count-In`**, **`.mid`** Tempo Map (auto-linked if matching filename), and **`Auto .MID`** generator (`480 TPQ`, dual-band kick 150 Hz + snare onset flux, `68..168 BPM`, `3/4` vs `4/4` vs `6/8`). Bidirectional `SectionSyncBus` sync with `LOOPER6`. | Enable `Loop` + `Auto A-D` to drive verse/chorus sections together with `LOOPER6`. |
| **`Click (Metronome Mono)`** | Global metronome: `Beats/Bar` (`1..32`), `Beat Unit` (`/1../16`), `Timbre` (`Soft Sine`, `Woodblock`, `Cowbell`), freqs (`250..3500 Hz`), Normal/Accent/Master vols (`-60..+6 dB`). | `Woodblock`, `Accent 1600 Hz (0 dB)`, `Normal 800 Hz (-6 dB)`. |
| **`Mono / Stereo Parallel Mixer`** | Blends `In 1/2` (Main) and `In 3/4` (Parallel). **`Mix`** (`0..100%`, default `50%`), **`Output Level`** (`-12..+12 dB`). | 100% Wet Reverb/Delay into `In 3/4`, `Mix 25%`. |
| **`Mono / Stereo Feedback Loop`** | Soft `Snd/Ret` loop with `tanh` saturation. **`Feedback`** (`0..100%`, default `35%`). | Controlled self-oscillating delay. |
| **`Mono / Stereo UltraFeedback Loop`** | Extended `Snd/Ret` loop. **`Feedback`** (`0..150%`, default `75%`), **`Ceiling`** (`-12..+12 dB`, default `+6 dB`). | `Feedback 110–130%` + `Ceiling +3 dB` for infinite *Freeze* pads. |
| **`Mono / Stereo Noise Gate (Sidechain)`** | **`Threshold`** (`-90..0 dB`, `-45`), **`Hysteresis`** (`-20..0 dB`, `-6`), **`Reduction`** (`-100..0 dB`), **`Attack`** (`0.1..50 ms`, `0.5`), **`Hold`** (`0..500 ms`, `40`), **`Release`** (`5..1000 ms`, `120`), **`SC LowCut`** (`20..500 Hz`, `85`), **`SC HighCut`** (`500..20000 Hz`, `4500`), **`Lookahead`** (`1.5 ms`, ON by default), yellow **`Key`** input. | Clean DI guitar into `Key` to trigger a Gate placed after a high-gain amp. |
| **`Mono / Stereo 9-Band Parametric EQ`** | 9 bands (`1:LC` to `9:HC`, default freqs `80..12000 Hz`), gain **`-15..+15 dB`**, Q **`0.3..18.0`**, slopes **`6..24 dB/oct`**, `Output Gain` (`-60..+15 dB`), real-time FFT (double-click toggles band, mouse wheel adjusts Q). | `80 Hz` low-cut + subtle `3200 Hz` dip to smooth bright IRs. |
| **`Mono / Stereo A/B Box (Router)`** | Clickless **`2 ms`** router: `1→2` (`Out A/B`) or `2→1` in **`Rev`** mode (`In A/B` for two guitars). | Guitar A / Guitar B selector in `Rev` mode. |
| **`PanBox (Mono -> Stereo)`** | Constant-power **`-3 dB`** center Mono → Stereo panner (`4 ms` smoothing), `Pan` (`-1.0..+1.0`). | Pan dual rhythm paths to `-0.7` / `+0.7`. |
| **`Mono / Stereo Matrix Mixer`** | **`1..32` strip** routing matrix (up to 64ch), **`Reverse`** mode, dynamic connected block names/colors, `Gain` (`-60..+12 dB`), `Pan` (`-1..+1`), per-strip `Bypass`, `mx_rt_{i}_{o}` routing. | In-ear stems mix or complex parallel FX distribution. |
| **`Mono / Stereo FX Loop (Hardware)`** | External hardware insert (auto-opens interface ports), `Send Gain` / `Return Gain` (`-60..+12 dB`). | Insert an analog pedal inside the digital graph. |
| **`MIDI Message Block`** | `ON Messages` / `OFF Messages` lists (9 MIDI event types incl. SysEx) + **`Link to Block (FAMC)`** (see Chapter 8). | Trigger external MIDI pedals or amp channel switching on scene changes. |

---

## Chapter 7 — `Stage Network & FOH Sync`

![Stage Network & FOH Sync Audio Routing](assets/network_audio_routing.svg)

Configured in **`Preferences → Stage Network & FOH Sync (Multi-Band / Click / Audio IP)...`** (UDP port **`47788`**, magic `'RGMX'`).

### 7.1 Cryptographic isolation, Master election & `FOH` mode
- **`Band Name` + `Passphrase`:** **SipHash-2-4** cryptographic isolation (`bandHash` + `bandSecret` + 128-bit per-epoch/token session keys). Every packet carries a SipHash-2-4 authentication tag.
- **Master Priority (`1..999`, `1` = highest):** automatic epoch/priority election and conflict resolution.
- **Multi-Band `FOH` mode:** activates automatically when more than one band is enabled (or forced). Runs as a **strict Slave**, provides a band context selector in the right sidebar, **blocks incoming MIDI by default** (`allowMidiInFoh` toggle), and disables Slave→Master return grants.

### 7.2 Unicast vs Multicast & Latency Profiles
| Setting | **Unicast** *(default)* | **Multicast** *(Live Stage LAN only)* |
| :--- | :--- | :--- |
| **Switch required** | Any standard Gigabit switch (Plug & Play) | Managed switch with **IGMP Snooping + Querier** (`239.255.x.y`, blocked on Wi-Fi / TV / Home) |
| **Max audio Slaves** | **8 audio Slaves** (16 clock Slaves) | **Unlimited** |
| **Downstream channels** | `2 / 4 / 6 / 8` ch | `2 / 4 / 6 / 8 / 16 / 24 / 32` ch |
| **Bit depth** | `16-bit PCM` (default), `24-bit PCM`, `32-bit Float` | `16-bit PCM`, `24-bit PCM`, `32-bit Float` (`64`-sample chunks) |

- **Latency profiles:**
  - **`Live Stage (Low Latency ~4 ms - Playing)`**: ~`5.5 ms` jitter buffer (`128..2048` samples), Slave HW buffer unchanged, **Multicast allowed**.
  - **`TV / Video Sync (~45 ms, Buf 512 - No Multicast)`**: ~`50 ms` jitter buffer, enforces Slave `Buf 512`.
  - **`Home Audio / CPL (~350 ms, Buf 1024 - No Multicast)`**: configurable **`350..1000 ms`** (default `500 ms`), enforces Slave `Buf 1024`.
- **Smart `SR Mismatch` handling:** if a Slave runs an incompatible sample rate (e.g., locked at `44.1 kHz` vs an `88.2 kHz` Master), it appears white with a red dot and **`[SR Mismatch X.Xk - Clock/MIDI Only]`**. Audio is muted to free a slot while **BPM clock and all MIDI keep flowing**.

### 7.3 Downstream (`Net In/Out`) & Upstream Return (`Return In/Out`) routing
- **Downstream (`Master → Slaves`):** route stems/Click into **`Net Out 1..N`** on the Master; receive on **`Net In 1..N`** on Slaves. Unused directions are labeled `(Slave Only)` / `(Master Only)` / `(Inactive)`.
- **Upstream Slave Return (`Slave → Master`, max 8 Slaves × 8 ch):** from the Master's right sidebar, assign `Ret: OFF / 2 / 4 / 6 / 8 ch` per Slave.
  - Each Slave gets a **fixed 8-port slice**: **`Return Out 1..8`** on Slave → **`[SlaveName] In 1..8`** on Master.
  - The slice remains locked even when `(Offline)` or `Ret: OFF` `(Not used)` so live stage patching never shifts.
  - Use **`Reset Band Slots`** (Master) to purge inactive reserved slices, or **`Reset Return Slots`** (Slave) to release local `Return Out 1..8` reservations.

---

## Chapter 8 — MIDI Assignments, Fractal SysEx Protocol (FAMC / MFC-101 / RJM), `MIDI Message Blocks` & Shortcuts

![Fractal / FAMC Bidirectional Sync & MIDI Y-Cable](assets/fractal_famc_wiring.svg)

### 8.1 Two-level MIDI assignment rules (System Channel vs Free Channels)

| Level | `Standard MIDI` (`128 CC / 128 Sc`) | `Axe-Fx II Sync` (`FAMC / MFC-101 / RJM`) |
| :--- | :--- | :--- |
| **A. Block Bypass (`BYP` / `X-Y`)** | `CC` on the **Reserved System Channel** (`systemChannel`, default **`Ch 1`**) | **`BLK`** or **`BLK-X/Y`** ID (`File → Axe-Fx II (FAMC / MFC-101 / RJM) Block -> CC Table...` — *note: 63 Axe-Fx II block definitions currently in code, 22 with default X/Y CCs; 8 Scenes*) |
| **B. Internal Parameters (`Cmd/Ctrl + M`)** | `CC` on a **Free (Non-System) MIDI Channel** (continuous expr, stomp, discrete menus, `Auto-Engage` with `Off Delay` on `[BYPASS / AUTO-ENGAGE]`) | Direct **`BLK`** link (`Axe-Fx II Block Sync`) |

- **Default System CCs (System Channel `Ch 1`):**
  - `Tuner`: **`CC 15`** | `Save Scene`: **`CC 16`** | `Save Preset + Rig`: **`CC 17`** | `Revert All`: **`CC 18`** | `Scene Select`: **`CC 34`** | `Tap Tempo`: **`CC 36`**.

### 8.2 Dynamic wiring presence detection (`BLK` Bypass & `BLK` Modifiers)
Before transmitting the block snapshot via SysEx (`0x0E`), RigMatrix scans active graph connections (`wiredNodeUIDs`):
- Whenever a module is **disconnected (unwired)** on the canvas in a scene or preset, **all `BLK` IDs tied to it** (both its Bypass `BLK` **and** any Modifier `BLK`s bound to its internal parameters) **automatically report absent** to the FAMC / MFC-101 controller.

### 8.3 Dedicated Fractal MIDI ports & Y-cable wiring
- Menu: **`Preferences → Axe-Fx II Dedicated MIDI Ports (FAMC / MFC-101 / RJM)...`** *(enabled in `Axe-Fx II Sync` mode)*.
- Selected ports are **excluded from `Soft-Thru`**, ignored by `LOOPER6`, and greyed out with **`[FAMC]`** in `Audio / MIDI Setup`.
- **MIDI Y-cable:** on the computer USB-MIDI interface side, separate **5-pin DIN** plugs (`MIDI OUT` TX pins 4/5 + `MIDI IN` RX pins 1/3) merge into one **bidirectional DIN port (5-pin or 7-pin)** on the FAMC Liquid Foot+ / MFC-101 / RJM pedalboard.

### 8.4 Custom PC mapping (`PCMAP`) & automatic scene-name suffix
- In **`File → Rig MIDI PC Mapping...`**, when `Custom PC -> Preset + Scene Mapping` (`useCustomPcMap`) is enabled, the 32-character preset name sent via SysEx **`0x0F`** is automatically formatted as **`"PresetName SceneName"`** (padded/trimmed to 32 ASCII chars, refreshed via `0x21 0x27` on every scene change).

### 8.5 Remote tuner (`0x0D`) & bidirectional sync
- In `Axe-Fx II Sync` mode, RigMatrix handles firmware (`0x08`), identity (`0x13`), block bitmap (`0x0E`), preset name (`0x0F`), preset number (`0x14`), scenes `0..7` (`0x29`), heartbeat (`0x10`), and real-time remote tuner packets (**`0x0D`**: note + fine cents).

### 8.6 `MIDI Message Blocks` & `Link to Block (FAMC)`
- Two editable lists with Test buttons: **`ON Messages`** (sent on engage) and **`OFF Messages`** (sent on bypass).
- **9 supported event types:** `Program Change (PC)`, `Control Change (CC)`, `Note On`, `Note Off`, `Pitch Bend (0..16383)`, `Channel Pressure (Aftertouch)`, `Poly Key Pressure`, `Transport (0=Start, 1=Stop, 2=Cont)`, and `SysEx (Hex Bytes)`.
- **`Link to Block (FAMC)`** *(in `Axe-Fx II Sync`)*: slaves the MIDI block to a local or `[Global]` target module. Displays an orange **`→ Target`** badge on the canvas; the MIDI Message Block is exposed to the controller **only while its target is wired** in the active scene.

### 8.7 Complete keyboard shortcuts table

*(Active everywhere in RigMatrix, including over third-party VST3/AU plugin windows)*

| Shortcut | Action |
| :--- | :--- |
| **`Cmd/Ctrl + N`** | `New Rig` |
| **`Cmd/Ctrl + O`** | `Open Rig...` |
| **`Cmd/Ctrl + S`** | `Save Rig` |
| **`Cmd/Ctrl + Shift + S`** | `Save Rig As...` |
| **`Cmd/Ctrl + Z`** | `Undo` (30 graph levels) |
| **`Cmd/Ctrl + Shift + Z`** | `Redo` |
| **`Cmd/Ctrl + R`** | `Rename Current Preset` |
| **`Cmd/Ctrl + Shift + R`** | `Rename Current Scene` |
| **`Cmd/Ctrl + L`** | Toggle **`Live View`** (`SCENES` / `LOOPER`) |
| **`Cmd/Ctrl + F`** | Toggle **`Fullscreen`** |
| **`Cmd/Ctrl + M`** | **`MIDI Learn`** *(inside a plugin / module window)* |
| **`Cmd/Ctrl + Q`** | `Quit` (with *Unsaved Changes* prompt) |
| **`Cmd/Ctrl + Wheel`** | Canvas zoom (`40% – 160%`) |
| **`Esc`** | Exit fullscreen Tuner (restores `SCENES`/`LOOPER`), exit Fullscreen, or dismiss `Pedalboard` zoom / dialogs |
