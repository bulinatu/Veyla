# Rebrand: Veyla

The product is now **Veyla**. This was a *visible-surface* rebrand: the names a
user sees changed, while internal target names, settings keys and the data
folder were kept to avoid breaking existing installs and pairings.

## What the user sees

- Window titles: `Veyla`, `Veyla Stream`, `Veyla Overlay`, `Veyla control center`.
- Shell header, Home, Advanced → About, the classic shell wordmark, updater
  messages and diagnostics: Veyla.
- Header: the logo tile draws a bold **V**, `Veyla` sits beside it at 17 px, and
  the version line under the name is gone. The tab row still starts with Home.
- Icon and logo are the same mark: a 28%-rounded violet→indigo tile
  (`#8B5CF6` → `#4F46E5`, 140°) with a white Inter Bold V at 46% of the tile.
  `tools/make_logo_icon.py` generates `assets/app.ico`, `assets/app.png` and the
  copy embedded by the shell (`ui/assets/app.ico`), and the header draws the
  same geometry in `widgets::logo_mark`. Both apply the same 0.6% downward
  optical nudge, so the taskbar icon and the in-app mark cannot drift apart.
- Executables in the package:
  - `veyla.exe` - the GPUI launcher (Rust), the only supported graphical app.
  - `veyla-engine.exe` - headless stream engine started by the launcher.
  - `veyla-ai-worker.exe` - disposable per-session AI worker.
  - `veyla-setup.exe` - the unified installer/updater/repair/uninstall engine.
- Release artifacts: `Veyla-<version>-setup.exe` and its `.sig` metadata.
- The in-app updater looks for the signed `setup.exe` and `.sig` assets and
  stores them in `%TEMP%` as `Veyla-<version>-setup.exe[.sig]`.

## What stayed internal (on purpose)

| Internal | Why |
|---|---|
| CMake target `veyla-engine` | output name is user-visible; the target is internal |
| `%APPDATA%\BetterRemotePlayNext` | keeps the existing settings, profiles and pairing; no migration risk |
| `next-settings.json`, `session.json` | same files the old shell used |
| `installer/` crate | builds `veyla-setup.exe`; the setup owns install, update, repair and uninstall |

Obsolete graphical launchers (`veyla-classic.exe`, `veyla-legacy.exe`) and the
old `brp.exe`/`brpnext.exe` target names are no longer built or packaged.

## The BetterRemotePlay name

**BetterRemotePlay is the original project name and remains a trademark of its
author.** It is kept in compatibility paths and legacy files, not as the
current product brand. The package README and Advanced → About say this
explicitly. All code and branding are original work.

## Name note

`Veil` was the working title; it is a registered word mark in the UK/EU in
classes 9/41/42 (software/games), so the shipped name is the coined **Veyla**,
which keeps the sound but is a distinct mark.

## Not changed

- The app icon (an abstract aurora controller) is brand-neutral and still fits.
- Settings keys (`ai.*`, `streaming.*`, ...) are unchanged.
- The updater payload format and footer magic are unchanged.
