## Description

<!-- Describe what this pull request changes and why. -->

## Contributor License Agreement (Required)

- [ ] **I have read and agree to the [RigMatrix Contributor License Agreement (CLA)](CONTRIBUTING.md#7-contributor-license-agreement-cla).** I grant **Edouard Bray (`DoudMusic`)**—and any future successor or acquirer of RigMatrix—a perpetual, irrevocable, worldwide, royalty-free, transferable, and sublicensable right to use, modify, distribute, and **relicense** this contribution under any license (open-source or proprietary/commercial), with credit in the contributors list.

## Checklist

- [ ] No heap allocations, blocking locks, or I/O in `processBlock()`.
- [ ] Backward compatibility preserved for existing `.rigmatrix` files (and older module binary states if modified).
- [ ] `MidiSyncBridge` SysEx framing/timings untouched (or verified on physical hardware).
- [ ] Release build succeeds cleanly on macOS and/or Windows with zero new warnings in `Source/`.
- [ ] `ARCHITECTURE_INVARIANTS.md` updated if any critical invariant changed.
- [ ] `changelog[version].md` updated for user-facing changes.
