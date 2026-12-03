# Dependency manifest - Veyla 3.0.0-beta23 pre-release

> Beta23 update: the signed component manifest now drives automatic
> verification and repair, and pins the official NeuralScreen 2.7.0 and
> DLSSG-SM86 0.4.2 archives as optional runtime packs. Those packs are fetched
> from their upstream releases, verified by SHA-256 and installed into
> `nr\native`; they are not redistributed by Veyla. See
> [53-beta23-dependency-manager.md](53-beta23-dependency-manager.md).

Status: **technical RC dependency audit complete**. The package can be built,
installed and started from the folder; distribution still requires the AGPL
source offer described below. No dependency is fetched at runtime from a
developer path, a build tree or `PATH`.

## What ships in the RC package

| Component | Version / source | Ships? | License / notice | If unavailable |
|---|---|---|---|---|
| `veyla.exe` | Rust/GPUI launcher, `ui/Cargo.toml` 3.0.0-beta22 | yes | project code; GPUI Apache-2.0; Rust MIT/Apache-2.0 | app cannot start |
| `veyla-engine.exe` | C++20 engine, CMake target `veyla-engine` | yes | project code; contains chiaki-ng AGPL-3.0-only-OpenSSL | app cannot stream |
| `veyla-ai-worker.exe` | disposable per-session AI worker | yes | project code | in-process fallback remains |
| `veyla-setup.exe` | GPUI unified installer from `installer/`; copied into the install folder | installed | project code; RSA-signed payload manifest and setup hash | app runs; updates/repair/uninstall unavailable until the latest setup is downloaded |
| FFmpeg DLLs | BtbN FFmpeg 9.1 LGPL shared, `n9.1-7-gb19b76de55` | yes (5 DLLs) | **LGPLv3**; `licenses/FFmpeg-LGPLv3.txt`, `licenses/FFmpeg-SOURCE.txt` | engine cannot decode; configure/package fails |
| `nvngx_dlss.dll` | NVIDIA DLSS 3.10.9.16 feature runtime, signed | yes | NVIDIA RTX SDKs License, object code; `licenses/NVIDIA-DLSS-NOTICE.txt` | DLSS SR unavailable, regular upscalers remain |
| AMD FidelityFX loader/upscaler/framegeneration | FSR SDK 2.4, signed | yes | AMD license permits binary redistribution with notice; `licenses/AMD-FSR-LICENSE.md` | FSR unavailable; DLSS/other path remains |
| `D3D12\D3D12Core.dll` | Microsoft Agility SDK 1.620 | yes | Microsoft Agility SDK terms; `licenses/MICROSOFT-D3D12-NOTICE.txt` | DX12/FSR 4 path unavailable |
| MSVC runtime | `vcruntime140*`, `msvcp140*`, `concrt140` from the build machine | yes | Microsoft redistributable | app may fail to start |
| Fonts | Noto Sans / Noto Sans Display | yes | SIL OFL; `licenses/FONTS-OFL.txt` | text rendering degrades |

## Build-time dependencies (not shipped)

| Dependency | Version / pin | License | Notes |
|---|---|---|---|
| Visual Studio 2022 + Windows SDK | C++ workload, x64 | Microsoft EULA | documented in `docs/build-reproducibility.md` |
| CMake | 3.25+ | BSD-style | |
| Rust | 1.90+ | MIT/Apache-2.0 | launcher and installer build |
| Installer crates | `ring` 0.17, `zip` 0.6, `winreg` 0.56, `windows-sys` 0.61 | ISC/Apache-2.0, MIT, MIT, MIT/Apache-2.0 | embedded in `veyla-setup.exe`; notices in the package source offer |
| mbedTLS | v2.28.10, commit `2fc8413...` | Apache-2.0 | FetchContent; static into engine |
| chiaki-ng | upstream `43728af2e639fecb8a7af1cd68c29820a40de973` + `patches/chiaki-ng-veyla-beta20.patch` | **AGPL-3.0-only-OpenSSL** | statically linked into engine; source offer required on distribution |
| nanopb / jerasure / gf-complete | pins in the chiaki-ng submodules | zlib / BSD-style | static |
| NVIDIA NGX headers | DLSS SDK 310.9.16, NGX API 1.5.0 | NVIDIA RTX SDKs License | headers are not in the package and are not redistributed |
| User-supplied DLSS-G proxy | 0.4.2, `version.dll` + `dlssg_sm86\*` | third-party, no redistribution grant | validated on RTX 4090 at 4x (real PS5) and 3x-6x (synthetic); never packaged |
| NVIDIA Optical Flow headers | tracked | MIT | compile-time |
| AMD FidelityFX headers | upscaler 4.1.2, frame generation 4.0.2 | MIT | compile-time |

## Optional user-supplied runtimes (not in the RC package)

| Runtime | License / reason | How to provide | Behavior without it |
|---|---|---|---|
| NeuralScreen worker (`nvngx.dll`, `nvngx_dlssnr.dll`, Spout DLLs) | **PolyForm Strict 1.0.0**, noncommercial and no redistribution without permission; `nvngx_dlssnr.dll` is a signature-mismatched 310.8 build | user installs the NeuralScreen package and either drops its native folder into `%APPDATA%\BetterRemotePlayNext\runtime-import` or uses `scripts/install-ai-runtime.ps1`; `BRP_NR_DIR` remains an advanced override | Neural Rendering is reported unavailable; DLSS SR and DLSS-G 2x from the NVIDIA driver remain available |
| Frame-generation proxy (`fg\version.dll` or `fg\winmm.dll`, `dlssg_sm86\*`) | NeuralScreen/third-party, no redistribution grant | same as above; both Veyla's `fg\` layout and the upstream 0.4.x root layout are accepted | DLSS-G stays at the driver-supported 2x; no 3x-6x. The 0.4.x `version.dll` layout armed on an RTX 4090 and was validated at 4x on a real PS5 stream; the older winmm-only package remains RTX 20/30-only |
| NVIDIA VFX legacy runtime | NVIDIA proprietary; the app no longer consumes it | developer-only probes | no effect; it is not packaged |
| TensorRT/RIFE weights | external; per-GPU engines | not part of 3.0 | RIFE is not used by the packaged app |

## Licensing conclusions

1. **FFmpeg**: the previous Gyan `full_build` is GPLv3. It is no longer used for
   the RC package. The packaged DLLs are the BtbN **LGPLv3 shared** build; the
   package includes the LGPL text and the exact source/build location.
2. **NeuralScreen**: the package must not ship the worker or its modified
   `nvngx_dlssnr.dll`. The RC package omits them. The app keeps the capability
   for users who install their own runtime and does not claim NR is active
   without it.
3. **NVIDIA DLSS SR**: `nvngx_dlss.dll` is a signed NVIDIA object-code runtime
   included under the NVIDIA RTX SDKs License with the required notice. The
   NGX header source is not in the package and remains a source-publication
   issue, not a binary-package issue.
4. **AMD FSR**: signed binaries are redistributed with the AMD notice; the
   license permits binary distribution.
5. **chiaki-ng**: AGPL-3.0-only-OpenSSL is statically linked into the engine.
   The package includes the full AGPL text, a source offer and attribution.
   Before public distribution, publish the corresponding source archive built by
   `tools/make_source_package.ps1` (or a compliant written offer) and keep the
   notice with the binaries.
6. **No secrets**: no `session.json`, pairing key, PSN token, local log or
   machine-specific path is in the package.
7. **Windows publisher signing**: the RC setup is not Authenticode-signed
   because no legitimate code-signing certificate is available.
   `tools/build_installer.ps1` accepts a certificate thumbprint or PFX and
   signs the payload executables before hashing the manifest, then signs the
   final setup and writes the detached update signature. This condition stays
   open until a trusted certificate and timestamp are supplied; see
   [`31-release-signing.md`](31-release-signing.md).

## Verification

- Package built with `tools/package_release.ps1`; the script refuses GPL FFmpeg,
  retired launchers, `nr\`, `nvidia-vfx\`, PDBe/libs/exps and missing notices.
- Clean install and first run were exercised from a path containing spaces and
  non-ASCII characters with isolated `%APPDATA%`.
- The updater applies a verified manifest and restores the previous version on
  a truncated payload.
- The in-app update was exercised end-to-end against a loopback staging release:
  signed setup discovery, download, verification, hand-off, install, rollback
  on failure, and restart at the new version.
- The local source archive is built with `tools/make_source_package.ps1`,
  inspected for secrets/artifacts, and hashed with a `.sha256` sidecar. It is
  not published by the packaging scripts.
