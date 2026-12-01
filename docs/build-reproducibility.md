# Build reproducibility

## Source and Chiaki patch

- Submodule: `vendor/chiaki-ng`
- Reachable upstream base: `43728af2e639fecb8a7af1cd68c29820a40de973`
- Patch: `patches/chiaki-ng-veyla-beta20.patch`
- Patch SHA256: `9692CC1CA541BCAA2A5CBF3A2278C91DD1ADCD611F7ABB8DCB2DB70818EFF634`

The patch is cumulative against the upstream base. It contains the four
formerly local Chiaki commits (MSVC VLA fixes, mbedTLS HMAC buffer fix, Takion
v20 parser/handshake) and Veyla's receive-window/EWMA changes. The submodule
gitlink must point at the upstream base; do not rely on unpublished local
commits.

## Generated Takion protobuf sources

`generated/takion/takion.pb.c` and `.h` are checked in. They were previously
generated into the gitignored `build/gen` directory, so a clean clone had no
`takion.pb.c` at configure time. The checked-in files are generated from
`vendor/chiaki-ng/lib/protobuf/takion.proto` at the pinned base with nanopb
`0.4.9.3`; `generated/takion/README.md` records the hashes and regeneration
command. The vendored nanopb runtime is `0.4.9.2`; both use
`PB_PROTO_HEADER_VERSION 40`.

A clean build does not need `protoc` or the nanopb Python generator.
`.gitattributes` keeps the patch and generated sources at LF so the recorded
hashes and `git apply` behavior are stable on Windows checkouts.

## External SDKs

The Windows build requires two external SDKs that are not redistributed by this
repository:

| Dependency | Required for | Configure variable | Default |
|---|---|---|---|
| FFmpeg 9.1 shared SDK | `brp_decode`, all streaming targets | `FFMPEG_ROOT` | `third_party/ffmpeg` |
| NVIDIA NGX/DLSS headers | DLSS SR, DLAA, DLSS Frame Generation | `NGX_SDK_INC` | legacy `third_party/nvidia-ngx/include` while tracked |

CMake never searches `PATH`, a global SDK, or an arbitrary developer directory.
It stops at configure time with an explicit error when a required file is
missing. Optional NVIDIA/AMD runtime DLLs are separate and are allowed to be
absent.

## FFmpeg SDK

Pinned asset (LGPL shared build, safe to bundle with notice):

```text
URL:    https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/latest/ffmpeg-n9.1-latest-win64-lgpl-shared-9.1.zip
SHA256: 8BDAF6DD7E4F884FC24112967EBE3880AB1F3EA77B31333BB274D9DCB37CEC4F
Size:   82,785,730 bytes
Root:   ffmpeg-n9.1-latest-win64-lgpl-shared-9.1/
```

The archive is BtbN's `n9.1-latest` **LGPLv3 shared** build. The x64 import
libraries report avcodec `63.24.100` and avutil `61.19.100`; the matching DLL
names are `avcodec-63`, `avformat-63`, `avutil-61`, `swscale-10` and
`swresample-7`. The archive contains `LICENSE.txt` (LGPLv3), which packaging
copies into the release package.

Required layout:

```text
third_party/ffmpeg/
  include/libavcodec, libavformat, libavutil, libswscale, libswresample
  lib/avcodec.lib, avformat.lib, avutil.lib, swscale.lib, swresample.lib
  bin/avcodec-63.dll, avformat-63.dll, avutil-61.dll,
      swresample-7.dll, swscale-10.dll
  LICENSE.txt
```

Provisioning:

```powershell
$zip = Join-Path $env:TEMP "ffmpeg-n9.1-lgpl-shared.zip"
Invoke-WebRequest `
  -Uri "https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/latest/ffmpeg-n9.1-latest-win64-lgpl-shared-9.1.zip" `
  -OutFile $zip -UseBasicParsing
$expected = "8BDAF6DD7E4F884FC24112967EBE3880AB1F3EA77B31333BB274D9DCB37CEC4F"
if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $expected) {
    throw "FFmpeg archive hash mismatch"
}
$tmp = Join-Path $env:TEMP "ffmpeg-n9.1-lgpl-shared"
Expand-Archive -LiteralPath $zip -DestinationPath $tmp -Force
New-Item -ItemType Directory -Force third_party\ffmpeg | Out-Null
foreach ($part in @("include", "lib", "bin", "LICENSE.txt")) {
    Copy-Item "$tmp\ffmpeg-n9.1-latest-win64-lgpl-shared-9.1\$part" `
      third_party\ffmpeg -Recurse -Force
}
```

If using another location, configure with `-DFFMPEG_ROOT=<absolute-path>`.
CMake checks every required header, import library and runtime DLL. A partial
or different-major SDK fails at configure time instead of producing a binary
that cannot start.

**Licensing:** this is the LGPLv3 shared build. The package ships the separate
DLLs, the LGPL text and the exact source/build location, so users can replace
the library. Do not substitute a GPL `full_build`; `tools/package_release.ps1`
checks the license text and refuses a non-LGPL runtime.

## NVIDIA NGX / DLSS SDK

The DLSS implementation is compiled in; the enhancement code is not optional.
NVIDIA's NGX headers are required at compile time, while the NGX core and
feature DLLs are runtime-only and may be absent. The build does not link
`nvsdk_ngx_d.lib`; the NGX entry points are resolved at runtime with
`LoadLibrary`/`GetProcAddress`, so only the header directory is needed.

Pinned provenance:

```text
Repository: https://github.com/NVIDIA/DLSS
Tag:        v310.9.16
Commit:     9981c6350dc58c0ce21f024fd65e31e851c31689
NGX API:    0x0000015 (1.5.0)
License:    NVIDIA RTX SDKs License (v. March 14, 2024)
```

The six headers currently tracked in this repository match that tag exactly:

| File | SHA256 |
|---|---|
| `nvsdk_ngx.h` | `DC38E7467CF415379C9D12AE1B6E4A494C453ED92720FB53E92AECB523E7B848` |
| `nvsdk_ngx_defs.h` | `EA23F33497CD274860D1C25A97644FCE807DCB0037C594547203343103FAD03E` |
| `nvsdk_ngx_defs_dlssd.h` | `2E97FE1595B1334F71B51724F2CB67496E8C296A7A2EEC5606DA53055882E716` |
| `nvsdk_ngx_helpers.h` | `5BCBADFE7478B802CF6D3ACA4DC5DDD7D0889B99726E69C63F9E9BD555F44471` |
| `nvsdk_ngx_helpers_d3d.h` | `EC75224F36ED6580BAAF250FA83620405AD81A1D98C2C436654A0C9CF6A6B8BA` |
| `nvsdk_ngx_params.h` | `943BC8CC5CDAE03B6303016FBAD3183636F2335AE27A2D18776798C3B4EFABBC` |

Provisioning (official NVIDIA repository, headers only):

```powershell
git clone --depth 1 --branch v310.9.16 --filter=blob:none --sparse `
  https://github.com/NVIDIA/DLSS.git "$env:TEMP\DLSS-310.9.16"
git -C "$env:TEMP\DLSS-310.9.16" sparse-checkout set --no-cone `
  "/include/" "/LICENSE.txt"
```

`--no-cone` and the leading slashes are required for the single-file
`LICENSE.txt` pattern; cone mode rejects it as a non-directory.

Then configure with
`-DNGX_SDK_INC="$env:TEMP\DLSS-310.9.16\include"`. Alternatively, install the
NVIDIA DLSS SDK and point `NGX_SDK_INC` at its `include` directory. Accept
NVIDIA's licence before using the SDK.

Keep `nvngx_dlss.dll`, `nvngx_dlssg.dll`, `nvngx.dll` and the NGX core outside
version control; they are user-supplied runtime files and the runtime directory
is gitignored.

The legacy `third_party/nvidia-ngx/include` copy is still accepted while it is
tracked, but CMake prints a warning. It must be removed from published source;
do not use it for a release build.

**Licensing/redistribution:** the NVIDIA RTX SDKs License permits distribution
of SDK materials only as incorporated in object code into an application,
subject to its conditions. It does not grant permission to redistribute the
header source. The tracked headers are therefore a publication blocker, not a
compile blocker. Removing them at `HEAD` does not remove them from existing Git
history; do not publish the full history until NVIDIA permission is obtained or
the source is published from a clean snapshot.

## Optional NVIDIA / AMD runtime trees

| Dependency | Compile | Runtime |
|---|---|---|
| `NGX_SDK_INC` | required (NGX headers) | no |
| `third_party/nvidia-ngx/runtime` | optional | optional DLSS feature runtime |
| `third_party/nvidia-vfx` | optional | optional NVIDIA VFX runtime |
| `third_party/neuralscreen` | optional | optional NR/frame-generation worker runtime |
| `third_party/amd-fsr/{api,upscalers,framegeneration}/include` | required for FSR compile | no |
| `third_party/amd-fsr/signedbin` | optional | optional AMD FSR feature runtime |

Missing optional runtimes must produce a graceful feature fallback, not a build
failure. The AMD/NVIDIA headers that are tracked are enough to compile the
existing enhancement paths; the proprietary runtime DLLs are not redistributed
by this repository.

## Clean-clone prerequisites

1. Windows x64, Visual Studio 2022 C++ workload, Windows SDK, CMake, Rust.
2. `git submodule update --init --depth 1` and gitlink at `43728af2...`;
   initialize `third-party/nanopb`, `third-party/jerasure` and
   `third-party/gf-complete` inside the submodule.
3. Checked-in `generated/takion/takion.pb.c` and `.h` (no `protoc` needed).
4. Provisioned FFmpeg 9.1 shared SDK in the layout above.
5. Provisioned NGX/DLSS headers, passed through `NGX_SDK_INC`.
6. CMake Release configure; it applies the tracked Chiaki patch.
7. Optional NVIDIA/AMD runtime DLLs only for the corresponding features.

The corresponding-source ZIP intentionally omits Git metadata. In that archive,
run `powershell -File tools\source-bootstrap.ps1` once before configuring; it
creates a local `vendor/chiaki-ng` Git tree, after which CMake applies the
tracked patch. This is a local build repository only, not a Veyla release
commit or tag.

A clean-clone Release build at
`3efc438b55e864f47b9d58784fdcaa1d74ec01f2` passed configuration, native engine
compilation, and direct-Cargo UI compilation. This document records the
prerequisites and source-level repair; runtime validation is separate.
Non-fatal warnings from that build are triaged in
[`docs/clean-build-warnings.md`](clean-build-warnings.md).
