# 21 - Release package (Veyla 3.0.0-beta22 RC)

`tools/package_release.ps1` builds the self-contained folder (and optional zip)
from `build-perf/Release` plus `third_party/` runtimes.

```powershell
cmake --build build-perf --config Release --target veyla-engine veyla-ai-worker --parallel 8
powershell -File tools\build_ui.ps1
powershell -File tools\build_setup.ps1
powershell -File tools\package_release.ps1 -NoZip
powershell -File tools\build_installer.ps1 -Version 3.0.0-beta22 `
  -SigningKey <release-key.b64> `
  -AuthenticodeThumbprint <code-signing-thumbprint>
```

`-AuthenticodeThumbprint` (or `-AuthenticodePfx`) is optional for local builds.
When supplied, the three payload executables are signed before the manifest is
hashed, the final setup is signed after the payload is appended, and the
detached `.sig` is written from the signed setup bytes. Without a certificate
the script still produces a valid Veyla-signed setup and prints
`Authenticode: not signed`. See [`31-release-signing.md`](31-release-signing.md)
for certificate requirements, PFX usage, verification and key rotation.

Outputs:

- `dist/Veyla/` - the verified payload folder used to build the installer.
- `dist/Veyla-3.0.0-beta22-setup.exe` - the supported signed installer.
- `dist/Veyla-3.0.0-beta22-setup.exe.sig` - signed setup hash metadata.
- `dist/Veyla-3.0.0-beta22-standalone.zip` - optional portable copy; not the
  supported install/update path.
- `dist/Veyla-3.0.0-beta22-source.zip` - corresponding-source archive built
  separately by `tools\make_source_package.ps1`; it is not embedded in the
  setup and is not uploaded by the packaging scripts.

`tools\publish_release.ps1` refuses to create a release unless the source
archive and its `.sha256` sidecar are present, and uploads them with the setup
pair. The archive is local until an authorized release is performed.

`dist/` is gitignored. The package is a build artifact, not committed.

## Contents

| Item | Purpose | Required |
|---|---|---|
| `veyla.exe` | Rust/GPUI launcher; the only supported graphical app. | yes |
| `veyla-engine.exe` | headless stream engine started by the launcher. | yes |
| `veyla-ai-worker.exe` | disposable per-session AI worker. | yes |
| `veyla-setup.exe` | unified installer, copied into the install folder by setup; owns install/update/repair/uninstall. | installed |
| `version.txt` | installed version (`3.0.0-beta22`). | yes |
| `README.txt` | user-facing setup, runtime and licensing summary. | yes |
| `avcodec-63.dll`, `avformat-63.dll`, `avutil-61.dll`, `swresample-7.dll`, `swscale-10.dll` | BtbN FFmpeg 9.1 **LGPLv3** shared runtime. | yes |
| `nvngx_dlss.dll` | signed NVIDIA DLSS SR feature runtime. | yes |
| `amd-fsr/` | signed AMD FidelityFX loader, upscaler and frame-generation DLLs plus AMD license. | yes |
| `D3D12/D3D12Core.dll` | Microsoft Agility SDK runtime (DX12 / FSR 4 path). | yes |
| `fonts/` | Noto Sans + Noto Sans Display for engine text. | yes |
| `app.ico` | shortcut icon. | optional |
| `vcruntime140*.dll`, `msvcp140*.dll`, `concrt140.dll` | app-local MSVC runtime; avoids requiring the VC redist. | yes |
| `licenses/` | FFmpeg LGPL/source, AMD FSR, NVIDIA DLSS, Microsoft D3D12, fonts and source-offer notices. | yes |

### Deliberately not included

- `veyla-classic.exe`, `veyla-legacy.exe`, `brp.exe`, `brpnext.exe` or any
  obsolete launcher.
- NeuralScreen's worker (`nvngx.dll`, `nvngx_dlssnr.dll`, Spout DLLs) and the
  frame-generation proxy. Their licenses do not permit redistribution without
  permission, and the NR DLL is a signature-mismatched build. Neural Rendering
  and DLSS-G above 2x remain supported when a user installs a runtime; DLSS-G
  2x uses the signed NVIDIA driver runtime. A user can drop the extracted
  `native` folder into `%APPDATA%\BetterRemotePlayNext\runtime-import`; the
  engine validates it and merges it into `<install>\nr\native` without
  overwriting existing files. `scripts/install-ai-runtime.ps1` exposes the same
  flow for a folder or ZIP and accepts both Veyla's `fg\` layout and the
  upstream 0.4.x root layout (`version.dll` + `dlssg_sm86\`). The older
  winmm-only SM75/SM86 proxy is not enabled on RTX 40; the modern 0.4.x layout
  is allowed only after the Worker reports it armed. See
  [`50-ai-pipeline.md`](50-ai-pipeline.md) for the validated 4x/6x evidence.
- NVIDIA VFX legacy runtime (the app does not consume it).
- probes, PDBs, import libraries, benchmark tools, local logs, settings,
  profiles, pairing data or machine-specific files.

The packaging script fails if a retired launcher, `nr/`, `nvidia-vfx/`, a
PDB/lib/exp, or a required notice is missing. It also refuses a non-LGPL
FFmpeg runtime.

## Personal data

The package contains **no** `session.json`, pairing keys, PSN account token or
account ID. Runtime data lives in `%APPDATA%\BetterRemotePlayNext` on the
machine that runs Veyla. A legacy `%APPDATA%\BetterRemotePlay` profile, when
present, is read once and imported without overwriting it.

## Runtime notes

- Windows 10/11 x64; a PS5 or PS4 on the same LAN.
- DLSS SR/DLAA and DLSS-G 2x need an NVIDIA RTX GPU and a recent driver.
  Without one the app still streams and uses the regular upscalers.
- Neural Rendering and DLSS-G above 2x need a separately installed vendor
  runtime; the UI shows NR as unavailable until then and never claims it is
  active when it is not.
- FSR SR/FSR-G use the signed AMD runtimes in `amd-fsr/`.
- The engine starts the AI worker next to itself. Missing/crashed worker
  falls back to the existing in-process path.
- No installer, console window or background service is required.
