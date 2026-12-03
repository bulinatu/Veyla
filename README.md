<p align="center">
  <img src="assets/app.png" width="112" alt="Veyla icon">
</p>

<h1 align="center">Veyla</h1>

<p align="center">
  <b>Play your PS5 on your PC. Without feeling the distance.</b><br>
  A low-latency Remote Play client for Windows, with GPU upscaling, frame
  generation and one-click updates.
</p>

<p align="center">
  <img alt="Platform" src="https://img.shields.io/badge/platform-Windows%2010%2F11-4F46E5">
  <img alt="Console" src="https://img.shields.io/badge/console-PS5-8B5CF6">
  <img alt="Version" src="https://img.shields.io/github/v/release/bulinatu/Veyla?label=version&color=6D28D9">
  <a href="https://ko-fi.com/bulinatu"><img alt="Support on Ko-fi" src="https://img.shields.io/badge/-buy%20me%20a%20coffee-FF5E5B?logo=kofi&logoColor=white"></a>
</p>

![Veyla home screen](docs/images/home-2.6.5.png)

---

> **3.0.0 beta 21 is the current published beta:** 15 complete themes, 41
> semantic color roles, a full custom theme editor, FSR and a unified installer.
> [Download beta 21](https://github.com/bulinatu/Veyla/releases/tag/v3.0.0-beta21).
> A Beta23 dependency-complete release candidate is prepared locally and **not
> published** yet. The latest stable build remains
> [2.7.10](https://github.com/bulinatu/Veyla/releases/tag/v2.7.10).

---

## What is Veyla?

Veyla connects your PC to a PlayStation 5 on the same network and streams the
game to a normal window - no browser, no console hacks, no account juggling.
The point is latency: frames are shown the moment they are decoded, and the
optional AI stages run on the GPU so they do not get in the way.

You pair once, pick a preset, and press **Connect & Play**.

## Beta vs stable

The latest beta is the active pre-release line. The stable build remains the
conservative choice if you want the older standalone package.

| Capability | **3.0.0 beta 23 RC** (local, unpublished) | **2.7.10** (latest stable) |
|---|---|---|
| Distribution | Unified per-user setup: install, update, repair and uninstall | Standalone ZIP + update executable |
| Update safety | RSA-signed setup, manifest/hash verification, rollback and active-stream guard | In-app update flow with standalone update package |
| Themes | 15 complete built-in themes, 41 semantic color roles, custom editor, HEX/RGB/alpha, live preview, import/export | Dark aurora theme only |
| Theme persistence | Custom themes saved and migrated; legacy `ui.palette` mapping | Not available |
| UI | Light and dark themes, compact 5-column theme cards, smooth inertial scrolling | Legacy dark shell |
| Upscaling | DLSS SR and AMD FSR 4.1.2 / 3.1.6 | DLSS SR only |
| Frame generation | DLSS-G 2x clean path; 3x–6x only with a validated user-supplied proxy (0.4.x `version.dll` layout validated on RTX 40, RTX 20/30 candidate; legacy SM75/SM86 on RTX 20/30); FSR-G | DLSS-G 2x–6x legacy path |
| Neural Rendering | Optional external runtime; not bundled; UI reports unavailable until installed | Optional external runtime |
| AI pipeline | Worker-owned proxy/NGX/NR lifecycle with authoritative requested/effective/max/generated status | Existing enhancement path |
| Transport | Adaptive receive window/queue and frame-buffer adaptation | Fixed transport/queue |
| Diagnostics | Stream and AI-worker metrics, queue depth, drops, IDR and worker latency | Basic live stream diagnostics |
| System tuning | Optional reversible Windows power optimization | Optimize preset |
| Corresponding source | Published source archive with SHA-256 sidecar | Source repository only |

> Beta features may still have known limitations. Read the
> [Beta23 RC release notes](docs/49-release-notes-3.0.0-beta23.md) and
> [known limitations](docs/KNOWN_LIMITATIONS.md) before installing.

## What you get

**Picture**
- 1080p60 by default, with a frame buffer of 0 - the lowest-latency path.
- DLSS Super Resolution on RTX, or AMD FSR 4.1.2 / 3.1.6 on Radeon, to clean up and upscale the stream.
- Native DLSS Frame Generation on DX12: official 2x on supported RTX GPUs.
  RTX 50 keeps native MFG; RTX 40 can use a validated user-supplied 0.4.x
  proxy for 3x-6x (RTX 20/30 is a candidate but not hardware-validated here).
  The older winmm-only SM75/SM86 package remains RTX 20/30-only. The Worker owns the proxy and reports whether it armed
  before any multiplier is shown as active. FSR-G is available with FSR.
- Optional Neural Rendering through a separately installed runtime. It is not
  bundled, and the UI reports it unavailable until the runtime is present.
  Drop the extracted `native` folder into
  `%APPDATA%\BetterRemotePlayNext\runtime-import` and restart; Veyla validates
  and merges it into `nr\native` automatically.
- Works with 30 fps games too: they stay 60 on the wire and frame generation
  keeps the motion smooth.

**Control**
- DualSense over USB or Bluetooth: sticks, triggers, touchpad, motion,
  lightbar, player LEDs.
- Haptics and adaptive triggers where the game uses them.
- Keyboard and mouse passthrough, per-game profiles.

**Quality of life**
- One window with Home, Stream, Video, Audio, Controller and Overlay pages.
- 15 built-in themes and 41 semantic color roles, with a custom theme editor,
  live preview, import/export and persistence.
- Settings save instantly - no Apply button, no restart.
- Unified installer/updater with repair, uninstall, transactional updates and
  rollback.
- Live diagnostics: latency, frame age, present lag, drops, codec, bitrate and
  AI-worker timing.

## Install

1. Download **`Veyla-3.0.0-beta21-setup.exe`** and its `.sig` from
   [Releases](../../releases/tag/v3.0.0-beta21). The stable 2.7.10 standalone
   build remains available from its own release for users who prefer it.
2. Run the setup. The default per-user location is
   `%LOCALAPPDATA%\Programs\Veyla`; administrator rights are not required.
3. Choose Start Menu and/or Desktop shortcuts. Veyla can launch when setup
   finishes.
4. On the PS5, enable **Settings > System > Remote Play > Enable Remote Play**.
5. In Veyla, press **Connect & Play** and enter the code shown on the console.

The beta setup is signed with the Veyla release RSA key for the update path.
It is **not Authenticode-signed**, so Windows SmartScreen may warn.

### First-time setup (2.7.0 and later)

With no console paired, a **Set up your PS5** chip appears on Home, above the
Navigation Dock. It opens **Settings > Pairing**:

1. Press **Discover** - your console appears with its name and address.
2. Press **Use**, then enter the 8-digit PIN shown by
   **PS5 > Settings > System > Remote Play > Link Device** and press **Pair**.
3. Optional, for play outside the LAN: **Open login** links a PSN account. Sign
   in through the browser, paste the redirect URL back and press **Link**.

The chip disappears once a console is paired.

Before 2.7.0 there was no setup screen at all: a new user could not discover or
pair from the app and had to open the previous C++ shell's *Streaming > Console*
page and pair there. That detour is no longer needed.


Your settings live in `%APPDATA%\BetterRemotePlayNext` (kept from the original
project name, so existing pairings keep working).

## Requirements

- Windows 10 or 11, 64-bit.
- A PS5 on the same LAN as the PC (wired is best). PS4 video is not supported.
- Optional: an NVIDIA RTX GPU for DLSS Super Resolution and Frame Generation.
  Without one, streaming and upscaling still work.
- Optional: AMD FSR / FSR-G requires a supported AMD path.
- Optional: Neural Rendering and DLSS-G above 2x require user-supplied runtimes
  that are not redistributed with Veyla.

## Updates

Veyla checks [Releases](../../releases) at launch. When a newer version exists,
the home screen offers the download. The signed setup verifies itself, applies
the update transactionally and reopens Veyla when you choose. You can also
update from **Settings > Updates**. Beta builds are published as pre-releases;
the stable channel remains on 2.7.10.

## Build from source

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
powershell -File tools\build_ui.ps1
powershell -File tools\build_setup.ps1
powershell -File tools\package_release.ps1 -NoZip
powershell -File tools\build_installer.ps1 -Version 3.0.0-beta23 `
  -SigningKey C:\secure\veyla-release-key.b64
# Optional release signing: add -AuthenticodeThumbprint <thumbprint>.
# See docs/31-release-signing.md before publishing anything.
```

You need Visual Studio 2022 (C++20), CMake 3.25+, Rust (stable), Python 3 for
the icon generator, the BtbN FFmpeg 9.1 **LGPL shared** SDK, and the NVIDIA
NGX/DLSS SDK headers. The pinned versions, SHA256 values and exact layout are
in [`docs/build-reproducibility.md`](docs/build-reproducibility.md); the full
dependency/licence manifest is
[`docs/dependency-manifest.md`](docs/dependency-manifest.md). CMake stops with
an explicit error if the configured SDK path is missing or incomplete, and it
never falls back to a system-wide installation.

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release `
  -DFFMPEG_ROOT="$PWD\third_party\ffmpeg" `
  -DNGX_SDK_INC="$env:TEMP\DLSS-310.9.16\include"
```

`vendor/chiaki-ng` is a submodule - initialize it, initialize its
`third-party/nanopb`, `third-party/jerasure` and `third-party/gf-complete`
submodules, and let CMake apply the tracked patch; do not use a dirty local
submodule. The NGX headers are proprietary and are not redistributed; do not
publish source or a build tree that contains them.

## Known limits

- **PS5 only for now.** PS4 is not supported yet: the video path is HEVC, and
  PS4 Remote Play is H.264. Discovery, pairing and input are already in place.
- Remote Play is capped at 1080p by the console; 1440p and 4K in Veyla are a
  client-side upscale, not a stream resolution.
- **Neural Rendering runtime is not bundled.** It is user-supplied; the UI
  reports it unavailable until installed. DLSS-G above 2x also needs the
  optional 0.4.x proxy on RTX 20/30/40; the legacy winmm package is RTX 20/30
  only.
- **FSR SR** is probe-validated; AMD end-to-end hardware validation is still
  outstanding. **Optical Flow** remains blocked on the known NVIDIA driver
  `32.0.16.2124` issue; the global-motion fallback is used.
- **Authenticode signing is pending.** The setup and payload use the Veyla RSA
  update signature, but are `NotSigned` to Windows; SmartScreen may warn.
- Known beta issues include toast overlap with the Navigation Dock, a built-in
  theme-card hit-testing question at the initial scroll position, two audio
  underruns observed in the short AI-on test, and a Start Menu shortcut
  parent-directory edge case.
- 150%/200% text scales are not exposed; the UI offers 90/100/110/125%.
- HDR output and advanced display modes are not part of the validated beta
  path. See [`docs/KNOWN_LIMITATIONS.md`](docs/KNOWN_LIMITATIONS.md) and the
  [Beta23 RC release notes](docs/49-release-notes-3.0.0-beta23.md).

## Roadmap

Not promises, just the direction - roughly in order:

- **PS4 video** - the H.264 path. Discovery, pairing and input already work; only
  the decoder choice is missing.
- **Controller overlay, built for streaming** - press a button, see it on
  screen: sticks, triggers and buttons live, with position, scale and opacity
  settings and a separate always-on-top window you can add in OBS. Off by
  default, opened from the in-game control centre.
- **Adaptive bitrate** - raise and lower from packet loss instead of a fixed
  number you have to tune yourself.
- **Haptics tuning** - rumble intensity and adaptive-trigger strength sliders.
- **Latency graph** - frame-time chart next to the numbers, plus one-click
  export of a diagnostics report.
- **Screenshots and clips** - a hotkey that saves a screenshot, and later the
  last few seconds of the stream.
- **Localisation** - more interface languages.

Ideas and bug reports are welcome in [Issues](../../issues).

## Support

Veyla is free, and it stays free. If it saves you a walk to the living room,
you can buy me a coffee - it goes into test hardware, the Windows build machine
and the hours spent chasing the last few milliseconds.

<p align="center">
  <a href="https://ko-fi.com/bulinatu"><img src="https://ko-fi.com/img/githubbutton_sm.svg" alt="Support Veyla on Ko-fi" height="38"></a>
</p>

## Credits

- [chiaki-ng](https://github.com/streetpea/chiaki-ng) - the Remote Play protocol
  implementation this project builds on (AGPL-3.0-only-OpenSSL).
- [FFmpeg](https://ffmpeg.org) - LGPLv3 shared build via
  [BtbN/FFmpeg-Builds](https://github.com/FFmpeg-Builds/FFmpeg-Builds).
- [GPUI](https://gpui.rs) by Zed Industries - the shell UI (Apache-2.0).
- Inter and JetBrains Mono - SIL Open Font License.
- Neural Rendering uses the separately installed NeuralScreen runtime; it is
  not redistributed with Veyla.

**Veyla is not affiliated with Sony Interactive Entertainment.** "PlayStation"
and "PS5" are trademarks of Sony Interactive Entertainment Inc. This project
ships no Sony code, no console modifications and no game content.

BetterRemotePlay is the original name of this project and remains a trademark
of its author; it survives only in compatibility paths such as
`%APPDATA%\BetterRemotePlayNext`.
