# Dependency manifest

**Status: HOLD.** This records the Windows Release prerequisites. A clean-clone
Release configuration, engine build, and direct-Cargo UI build passed at commit
`3efc438b55e864f47b9d58784fdcaa1d74ec01f2`; packaging and publication have not
occurred. No dependency is silently fetched from a developer machine.

| Dependency | Version | Source / pin | SHA256 | Expected location | License / redistribution | Provisioning | If unavailable |
|---|---|---|---|---|---|---|---|
| chiaki-ng | upstream `43728af2e639fecb8a7af1cd68c29820a40de973` + cumulative Veyla patch | `https://github.com/chiaki-ng/chiaki-ng.git`; `patches/chiaki-ng-veyla-beta20.patch` | patch `9692CC1CA541BCAA2A5CBF3A2278C91DD1ADCD611F7ABB8DCB2DB70818EFF634` | `vendor/chiaki-ng` submodule | AGPL-3.0-only-OpenSSL | submodule + CMake patch | configure/build fails |
| chiaki-ng build submodules | nanopb 0.4.9.2 `160d4f09e5fabb2b66aa2dea32d4f38ace2c4b3f`; jerasure `505ccb4bc69eee8d7ea40a6089a056b99671134f`; gf-complete `fa54a4670a5705c84abf6c24b92b0cd479625478` | nested gitlinks in `https://github.com/chiaki-ng/chiaki-ng.git` | commit pins | `vendor/chiaki-ng/third-party/{nanopb,jerasure,gf-complete}` | nanopb zlib; jerasure/gf-complete BSD-style | `git -C vendor/chiaki-ng submodule update --init --depth 1 ...` | configure/build fails |
| mbedTLS | 2.28.10; annotated tag object `f2f9399769ac5dafb75d9da7f6895b7b0da50efd` (`v2.28.10`), peeled commit `2fc8413bfcb51354c8e679141b17b3f1a5942561` | `https://github.com/Mbed-TLS/mbedtls.git` via FetchContent | CMake `GIT_TAG` pins the tag object; resolved commit is `2fc8413...` | build `_deps` | Apache-2.0 | CMake FetchContent | configure/build fails |
| FFmpeg shared SDK | 9.1, `ffmpeg-9.1-full_build-shared.zip`, 104,990,867 bytes; avcodec 63.24.100, avutil 61.19.100 | `https://github.com/GyanD/codexffmpeg/releases/download/9.1/ffmpeg-9.1-full_build-shared.zip` (GitHub release asset digest; winget `Gyan.FFmpeg.Shared` 9.1) | `D010A19B78D5EAE62DCA8D4C7F195ACD56DAE8ED6FB85F72821EDD9437DA2898` | `third_party/ffmpeg/{include,lib,bin}`, override with `FFMPEG_ROOT` | **GPLv3** (Gyan full build); redistribution requires compliance review | user-supplied SDK, SHA256-verified; CMake validates headers/libs/DLLs | configure fails with a precise missing-file error |
| NVIDIA NGX/DLSS SDK headers | DLSS SDK 310.9.16, NGX API 1.5.0 (`NVSDK_NGX_VERSION_API_MACRO 0x15`), copyright 2018-2025 | `https://github.com/NVIDIA/DLSS` tag `v310.9.16`, commit `9981c6350dc58c0ce21f024fd65e31e851c31689`; file hashes in `docs/build-reproducibility.md` | six pinned header hashes; license `D4216E39EBEF5F9B50A6712EBB37BEEB5379862A67733A9999C651F21592AAF0` | external `NGX_SDK_INC`; legacy `third_party/nvidia-ngx/include` while tracked | **NVIDIA RTX SDKs License** (v. 2024-03-14), proprietary; object-code distribution only | user-supplied/pinned NVIDIA SDK; CMake checks header presence | configure fails with a clear message; DLSS code remains compiled in |
| NVIDIA Optical Flow headers | 2018-2024 | tracked in repo | per-file hashes not recorded | `third_party/nvidia-of` | MIT | tracked | NVOF compile path unavailable |
| AMD FidelityFX headers | upscaler 4.1.2, frame generation 4.0.2 | tracked in repo | per-file hashes not recorded | `third_party/amd-fsr/{api,upscalers,framegeneration}/include` | MIT | tracked | FSR compile path unavailable |
| Agility SDK | D3D12 header + `D3D12Core.dll` | tracked in repo; Microsoft DirectX SDK | binary hash not recorded | `third_party/agility-sdk/include`, `x64` | Microsoft MIT header; D3D12Core under Microsoft redistribution terms | tracked / package runtime | D3D12 feature path unavailable |
| NVIDIA DLSS runtime | user-supplied `nvngx_dlss.dll` | NVIDIA driver/runtime | not pinned | `third_party/nvidia-ngx/runtime` | NVIDIA proprietary | user-supplied | DLSS feature unavailable; build unaffected |
| NVIDIA VFX runtime | user-supplied | NVIDIA VFX SDK | not pinned | `third_party/nvidia-vfx/runtime` | NVIDIA proprietary (licenses in tree) | user-supplied | VFX feature unavailable; build unaffected |
| NeuralScreen runtime | user-supplied | NeuralScreen package | not pinned | `third_party/neuralscreen/native` | proprietary/unknown | user-supplied | NR/FG runtime unavailable; build unaffected |
| AMD FSR signed binaries | user-supplied | AMD FidelityFX SDK | not pinned | `third_party/amd-fsr/signedbin` | AMD terms | user-supplied | AMD FSR feature unavailable; build unaffected |
| MSVC / Windows SDK | VS 2022, Windows 10/11 SDK | Microsoft | n/a | toolchain | Microsoft EULA | installed | build fails |
| CMake | 3.25+ (observed 4.4.4) | cmake.org | n/a | toolchain | BSD-style | installed | build fails |
| Rust | stable 1.90+ (observed 1.100.0) | rustup | n/a | toolchain | MIT/Apache-2.0 | installed | UI build fails |

## Generated Takion sources

The Takion protobuf C sources are checked in at `generated/takion/` so a clean
clone does not need `protoc` or the nanopb generator. They are generated from
`vendor/chiaki-ng/lib/protobuf/takion.proto` at the pinned chiaki base with
nanopb `0.4.9.3`; the exact hashes and regeneration command are in
`generated/takion/README.md`. The generated code derives from chiaki-ng's
AGPL-3.0-only-OpenSSL proto. The previously used gitignored `build/gen` path is
no longer referenced by CMake.

## mbedTLS pin form

CMake pins the annotated tag object
`f2f9399769ac5dafb75d9da7f6895b7b0da50efd` (`v2.28.10`). FetchContent peels it
to commit `2fc8413bfcb51354c8e679141b17b3f1a5942561`. The tag object is not a
commit; the pinned dependency itself is unchanged.

## FFmpeg provisioning recommendation

Use **A: user-supplied SDK, SHA256-verified** for release and offline builds.
It avoids redistributing a GPLv3 binary package without review. For CI, an
optional bootstrap may download the exact versioned GitHub asset above and
verify the recorded SHA256; never use the rolling `ffmpeg-release-full-shared`
alias. Do not bundle the package until GPLv3 notices/source obligations are
reviewed.

## NVIDIA NGX resolution

The DLSS implementation stays compiled in; no DLSS code is removed or made
optional. The build dependency is resolved by treating the NGX headers as an
external SDK:

- CMake accepts `-DNGX_SDK_INC=<DLSS-SDK>/include`.
- The legacy `third_party/nvidia-ngx/include` path is accepted with a warning
  only while those headers remain tracked.
- CMake stops with a clear error when no NGX header directory is available.
- The pinned header set is the official `NVIDIA/DLSS` `v310.9.16` tag and
  matches the six files currently in the working tree.

This is not a compile blocker today because the headers are tracked. It is a
**redistribution blocker**: NVIDIA's licence does not permit publishing the
header source. A later public-source remediation must remove the tracked
headers and update the build to require the external SDK. Removing them at
`HEAD` does not remove them from existing Git history; a public source release
needs either NVIDIA permission or a clean snapshot without that history.

## FFmpeg pin

The GitHub release asset digest matches the winget manifest and is recorded in
this file. The package is downloaded by the developer, never silently fetched
by CMake. `FFMPEG_ROOT` may point at an equivalent extracted copy, but the
header/import-library/DLL names and ABI majors must match the checked layout.

## Clean-clone rule

A fresh checkout must fail clearly when FFmpeg or the NGX headers are absent.
It must never inspect a global SDK, `PATH`, or an arbitrary developer
directory. Optional NVIDIA/AMD runtime DLLs may be absent; their features must
degrade gracefully at runtime.
