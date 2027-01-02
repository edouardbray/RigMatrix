# Contributing to RigMatrix

Thank you for your interest in contributing to **RigMatrix**! Because RigMatrix is designed for live stage reliability at low buffer sizes (down to 64 samples), every change must respect the real-time, compatibility, and hardware-calibration rules below.

---

## 1. Real-Time Audio Safety (Non-Negotiable)

All code executing inside `processBlock()` (and any helper called from the audio thread or `RealtimeWorkerPool`) must be strictly **lock-free and allocation-free**:

- **Zero heap allocation:** No `new`, `delete`, `std::vector::push_back`, `std::string` concatenation, `AudioBuffer::setSize`, or `operator[]` insertions into maps. Pre-allocate all scratch, pre-capture, and history buffers in `prepareToPlay()`.
- **Zero blocking locks:** Never acquire `juce::CriticalSection`, `std::mutex`, or unbounded `SpinLock` loops on the audio thread. Use atomics, `ScopedTryLockType` queues drained on the Message Thread (see `MidiOutputMerger::txLogQueue`), or RCU-style pointer swaps with deferred retirement (see `BackingTrackProcessor::rtActiveMapPtr`).
- **Zero system calls / I/O:** No file access, logging, timers, or sleeps in `processBlock()`.
- **Fixed CPU cost:** Prefer analytical/linear DSP with constant per-sample CPU over input-dependent iterative solvers.
- **Channel / buffer aliasing:** JUCE audio buffers may alias input and output channels in-place. Always read dry input samples before clearing or writing output channels (especially in multi-out modules like `LOOPER6` and `MatrixMixer`).

---

## 2. Backward Compatibility (`.rigmatrix` & Binary States)

Existing users rely on concerts built in older RigMatrix releases:

- **Preserve all XML attributes** in `.rigmatrix` files. When adding new settings, provide safe defaults when an attribute is absent.
- **Keep `<RIG_GLOBAL>` deduplicated:** Never duplicate Base64 state blobs of global blocks (`globalSpilloverId > 0`) inside `<PRESET_DATA>` or `<NSTATE>`.
- **Append magic-tagged extensions** when extending module binary state blobs (e.g., `LOOPER6` chain `"LPR6"` → `"LPR7"` → `"LPR8"` → `"LPR9"`). Never change the layout of earlier blocks.
- **Respect the retired plugin pool (`ownerPreset = -999`):** Never hot-destroy VST3/AU plugin instances during graph reloads, preset switches, or undo operations.

---

## 3. Hardware-Calibrated Protocols & UI Rules

> [!WARNING]
> **Do not alter `MidiSyncBridge` SysEx framing, checksums, or `juce::Thread::sleep` timings in `sendFractalPacket()`** unless you are testing directly on physical Axe-Fx II / FAMC Liquid Foot+ / MFC-101 / RJM hardware. These timings and packet layouts were calibrated against real foot controllers.

- **Keep `ClickProcessor` and `Looper6Processor` locked to `MasterTempoEngine::ppqPosition`.** Do not decouple the click from the shared master clock.
- **Preserve the dark studio LookAndFeel (`0xff161920`)** and native OS window chrome/dialogs (`useNativeTitleBar = true`, `juce::NativeMessageBox`).
- **UTF-8 safety in JUCE strings:** For any non-ASCII UI text literal, wrap ASCII hex escapes in `juce::CharPointer_UTF8` to avoid platform/compiler encoding issues.
- **Avoid unrelated refactoring:** Keep pull requests focused on the change at hand—do not reformat or split large files like `MainComponent.cpp` without prior agreement.

---

## 4. Key JUCE Gotchas in This Codebase

- `juce::MidiMessageSequence::addEvent(msg, timeAdjustment)` **adds** `timeAdjustment` to `msg.getTimeStamp()`. Always set `msg.setTimeStamp(ts)` and call `dst.addEvent(msg)` when copying events.
- `juce::MidiFile` exposes `setTicksPerQuarterNote(tpq)` (not `setTimeFormat()`).
- In `Looper6Processor::Editor::showMidiMapModal()`, own dynamic labels in `juce::OwnedArray<juce::Label>` and call `inner.removeAllChildren()` (never `deleteAllChildren()`). Always call `liveView.clearEmbeddedLooper()` before destroying or rebuilding nodes.
- Do not call `params[i]->setValueNotifyingHost(...)` in a loop immediately after `proc->setStateInformation(...)`; third-party AudioUnits/VST3s may reset internal state.

---

## 5. Build, Verify & Version Workflow

### Before Opening a Pull Request
1. Read [`ARCHITECTURE_INVARIANTS.md`](ARCHITECTURE_INVARIANTS.md) for any subsystem you touch.
2. Build in **Release** mode with zero new warnings in `Source/`:
   - **macOS:**
     ```bash
     /Applications/Xcode.app/Contents/Developer/usr/bin/xcodebuild \
       -project Builds/MacOSX/RigMatrix.xcodeproj \
       -scheme "RigMatrix - App" \
       -configuration Release \
       -derivedDataPath Builds/MacOSX/DerivedData \
       build
     ```
   - **Windows:** Build `Release | x64` from `Builds/VisualStudio2026/RigMatrix.sln`.
3. If you added/removed source files, modules, or `BinaryData` assets, regenerate project files using:
   ```bash
   /Applications/JUCE/Projucer.app/Contents/MacOS/Projucer --resave RigMatrix.jucer
   ```
4. If bumping the version (`X.Y.Z.W` and hex, e.g., `2.3.3.12` = `0x203030c`), update synchronously:
   - `RigMatrix.jucer`
   - `JuceLibraryCode/JuceHeader.h`
   - `Builds/MacOSX/Info-App.plist`
   - `Builds/MacOSX/RigMatrix.xcodeproj/project.pbxproj`
   - `Builds/VisualStudio2026/resources.rc`
   - `Builds/VisualStudio2026/RigMatrix_App.vcxproj`
   - Unified release notes file `changelog[version].md` (single `# RigMatrix v[version]` heading grouped into *New Features & Improvements*, *Real-Time & Engine Hardening*, and *Bug Fixes*).

---

## 6. Code Style & Language

- **Code, comments, docs, and commit messages:** English.
- **Documentation:** Keep concise English headers/docstrings explaining invariants, threading contracts, and state-blob versions.
- **License & Relicensing (CLA):** RigMatrix is currently distributed under the **GNU General Public License v3.0 (GPLv3)** (see [`LICENSE`](LICENSE)), **however all external contributions are accepted exclusively under the Contributor License Agreement (CLA) in Section 7 below.**

## 7. Contributor License Agreement (CLA)

> [!IMPORTANT]
> **Please read carefully before opening a Pull Request.** By submitting any contribution (code, patches, documentation, or assets) to RigMatrix, you agree to the following terms so that **Edouard Bray / DoudMusic** (and any future successor or acquirer of RigMatrix) retains full freedom to evolve, relicense, or transfer the project:

1. **Grant of Rights & Relicensing:** You grant **Edouard Bray (`DoudMusic`)**, as well as his **heirs, successors, and assigns (including any future acquirer of RigMatrix)**, a **perpetual, irrevocable, worldwide, royalty-free, transferable, and sublicensable license** to use, copy, modify, merge, publish, distribute, sell, and **relicense your contribution under any license terms**—whether open-source or proprietary/commercial—without any further permission, notification, or compensation.
2. **Economic Rights Waiver (Where Permitted by Law):** To the fullest extent permitted by applicable law, you waive any claim of ownership or economic rights over the RigMatrix application and its source repository arising from your contribution, and agree that **Edouard Bray / DoudMusic** (or any future owner) has sole authority to change RigMatrix's license or commercialize future versions.
3. **Attribution (Moral Rights):** In return, your name/handle will be credited in the project's **Contributors** list (where applicable, recognizing non-waivable moral rights of authorship under French/EU law).
4. **Original Work & Authority:** You represent that your contribution is your original work (or that you hold all rights required to grant these terms) and does not knowingly incorporate third-party code under incompatible license obligations.
5. **No Future GPLv3 Obligation:** While the current public release is GPLv3, you acknowledge that **Edouard Bray / DoudMusic** has no obligation to keep future releases of RigMatrix under the GPLv3.

*For any substantial contribution, you may be asked to confirm acceptance explicitly inside the Pull Request template (`"I have read and agree to the RigMatrix Contributor License Agreement"`).*

> **Note:** This CLA applies solely to RigMatrix source code and contributions. Third-party dependencies (such as the JUCE framework and Steinberg ASIO headers) remain governed by their respective upstream licenses.

## 8. Pull Request Checklist

- [ ] I have read and agree to the **RigMatrix Contributor License Agreement (CLA)** (Section 7), granting Edouard Bray / DoudMusic (and any successor/acquirer) the irrevocable right to use, redistribute, and relicense this contribution under any license.
- [ ] No allocations, blocking locks, or I/O in `processBlock()`.
- [ ] Backward compatibility verified with existing `.rigmatrix` files (and older module state blobs if changed).
- [ ] `MidiSyncBridge` SysEx protocol and timings untouched (or verified on physical hardware).
- [ ] Release build succeeds cleanly on macOS and/or Windows with zero new warnings in `Source/`.
- [ ] `ARCHITECTURE_INVARIANTS.md` updated if any critical invariant changed.
- [ ] `changelog[version].md` updated for user-facing changes.
