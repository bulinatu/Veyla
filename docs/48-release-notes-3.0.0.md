# Veyla 3.0.0 beta 20 — release notes and install guide

Status: **beta / pre-release**. Public distribution remains conditional on
Authenticode signing and publication of the corresponding-source archive.

## What is included

Veyla 3.0.0 beta 20 is one application with one unified installer:

- `veyla.exe` — Rust/GPUI launcher and control center.
- `veyla-engine.exe` — headless Remote Play engine.
- `veyla-ai-worker.exe` — disposable per-session enhancement worker.
- `veyla-setup.exe` — the same executable for install, update, repair and
  uninstall.

The signed setup `Veyla-3.0.0-beta20-setup.exe` is the supported release
artifact. The setup is signed with the existing Veyla RSA update key. The
executables are **not Authenticode-signed** in this environment.

## Major changes

- Unified installer, updater, repair and uninstall path with transactional
  updates, manifest/hash verification, rollback, shortcuts and HKCU
  registration.
- Phase 4.4 launcher interface with 15 complete built-in themes and 41
  individually customizable semantic color roles.
- Custom theme creation, editing, duplicate and delete; HEX/RGB/alpha controls;
  quick colors; live preview; per-role reset; safe save/cancel/reset.
- Theme import/export using a versioned bundle and the settings folder’s
  `themes-export.json`.
- Theme persistence and migration, including the legacy `ui.palette` order.
- Compact 5-column theme cards, improved surfaces/text/borders/status colors,
  better light-theme readability, submenu scaling and minimum-window fixes.
- Smooth inertial scrolling on the main page, device picker, saved-profile list
  and in-stream control center.
- Existing adaptive transport, DLSS SR, DLSS-G 2x and AI Worker architecture
  remain in place. Neural Rendering remains a user-supplied optional runtime.

## Validation summary

Phase 4.5 validated the packaged beta20 revision:

- Fresh install, upgrade from the previous beta20 package, repair and uninstall
  in isolated directories.
- Settings, profiles and pairing data preserved across install, upgrade, repair
  and default uninstall.
- Setup payload manifest, update signature and embedded manifest verified.
- Theme editor save/cancel/reset, import/export, cross-install transfer and
  restart persistence verified.
- Two real PS5 sessions completed. The DLSS SR + DLSS-G 2x session ran for
  153 seconds: 9,133 frames, 59.6 fps average, 0 lost source frames, 2 stale
  drops, 0 encoder drops, 0 pair aborts. The AI worker completed 4,294/4,294
  submissions at session end; delivery averaged about 5.1 ms (p95 about 8.0 ms).
- A second real PS5 session with AI off ran for about three minutes at 60 fps
  with no active-stream drops. Its final teardown summary includes
  stream-window-close stale-presentation drops and is not used as core
  transport evidence.
- No black-frame events, presentation failures or orphan Veyla processes were
  observed.

The full evidence report is the local Phase 4.5 report and provenance file.

## Known issues and limitations

- Theme save/import/error toasts overlap the Navigation Dock and submenu.
- Built-in theme card Apply/Customize buttons did not respond to synthetic
  clicks at the initial Appearance scroll position; the same buttons responded
  after scrolling. This remains a manual hit-testing confirmation item.
- Two audio underruns were observed during the short AI-on session; no audible
  artifact was captured.
- Start Menu shortcut creation requires the
  `%APPDATA%\Microsoft\Windows\Start Menu\Programs` parent directory to exist.
- Layout can overlap the dock at smaller window sizes and increased scaling.
  Content remains scrollable.
- Neural Rendering runtime is user-supplied and was not active in Phase 4.5
  (`nr=0`). DLSS-G above 2x also requires the optional SM86 proxy.
- NVIDIA Optical Flow remains blocked on driver `32.0.16.2124`; the global
  motion fallback is used.
- FSR SR worker validation remains probe-level; AMD end-to-end validation is
  still outstanding.
- The 150%/200% text scales are not exposed in the UI; 90/100/110/125 are.
- Active-stream update protection was live-validated in Phase 4.3 but not
  repeated in Phase 4.5.
- Authenticode signing is pending; SmartScreen may warn.
- Public AGPL source publication is required with the binaries.
- Automatic UAC relaunch is not implemented for protected custom paths.
- Source builds are validated but not bit-identical; no deterministic
  reproduction claim is made.

## Installation

1. Run `Veyla-3.0.0-beta20-setup.exe`.
2. Choose the per-user folder. The default is
   `%LOCALAPPDATA%\Programs\Veyla`.
3. Choose Start Menu and/or Desktop shortcuts.
4. Finish the wizard. Veyla can launch when installation completes.

Existing `%APPDATA%\BetterRemotePlayNext` data is reused; setup does not delete
settings or pairing by default.

## Updates

Use the Home update banner or **Settings > Updates**. Veyla verifies the signed
setup and `.sig` before execution. Disconnect an active Remote Play session
before pressing Install & restart. The setup waits for the launcher, engine and
worker, applies the update transactionally and restarts Veyla.

## Repair

Run the installed `veyla-setup.exe` and choose **Repair**. Repair verifies the
signed manifest and restores missing or corrupt files. It does not touch
settings or profiles.

## Uninstall

Run the installed `veyla-setup.exe` and choose **Uninstall**, or use Windows
Installed Apps. Uninstall removes manifest-owned files, shortcuts and HKCU
registration. It preserves `%APPDATA%\BetterRemotePlayNext` by default. An
explicit option can remove settings and pairing as well.

## Enhancement support

**Bundled:** DLSS SR, DLSS-G 2x where supported by the NVIDIA driver, AMD FSR
and FSR-G runtimes where supported, and the standard upscalers.

**Optional user-supplied:** Neural Rendering worker/runtime and the SM86
frame-generation proxy. These are not redistributed because of their licenses.
The UI reports Neural Rendering unavailable until a user installs a runtime.

**Hardware-dependent:** DLSS SR/DLSS-G require a supported NVIDIA RTX GPU and
driver. FSR requires a supported AMD GPU or compatible fallback path.
Enhancement quality and availability depend on the GPU, driver and game frame
content.

## Source and licenses

chiaki-ng is licensed under AGPL-3.0-only-OpenSSL and is statically linked into
the engine. The corresponding source archive contains the Veyla working-tree
snapshot, the pinned chiaki-ng base
`43728af2e639fecb8a7af1cd68c29820a40de973`, the Veyla patch, initialized
third-party sources, build instructions and notices.

The binary package includes `licenses/` with FFmpeg LGPLv3/source, AMD FSR,
NVIDIA DLSS, Microsoft D3D12, fonts OFL and the source offer. Publish the
source archive or a compliant written offer with the binaries.

## Code-signing status

The setup and payload executables are **not Authenticode-signed** in this
environment. They are validly signed by the Veyla release RSA key for the
in-app update path. A legitimate trusted code-signing certificate and
timestamp are still required before public distribution; see
`docs/31-release-signing.md`. No self-signed certificate was created and no
Authenticode signature is claimed.

## Build provenance

The release commit is the commit tagged `v3.0.0-beta20`. The source archive’s
`build-info.json` records the exact commit and source hash. The local
provenance report `Veyla-3.0.0-beta20-provenance.json` records the source,
launcher, engine, worker, setup and signature hashes, tool versions and
Authenticode status.

The source snapshot is an uncommitted working tree only until the release
commit is created. A committed release revision, tag and clean rebuild are
required for a reproducible public revision; the beta artifacts are built from
the release commit. Bit-identical reproduction is not claimed.
