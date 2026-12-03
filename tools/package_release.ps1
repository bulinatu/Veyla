# Builds a self-contained Veyla RC folder (and zip) from build-perf/Release.
# The user profile is never copied: session.json lives in %APPDATA%, not here.

param(
    [switch]$NoZip,
    [string]$Version = ""
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$release = Join-Path $root "build-perf\Release"
$distRoot = Join-Path $root "dist"
$dest = Join-Path $distRoot "Veyla"
$version = $Version
if ([string]::IsNullOrWhiteSpace($version)) {
    $cmakeText = Get-Content -LiteralPath (Join-Path $root "CMakeLists.txt") -Raw
    if ($cmakeText -match 'set\(BRP_APP_VERSION_STRING\s+"([^"]+)"\)') {
        $version = $Matches[1]
    } elseif ($cmakeText -match "project\s*\(\s*BetterRemotePlay\s+VERSION\s+([0-9.]+)") {
        $version = $Matches[1]
    }
}
if ([string]::IsNullOrWhiteSpace($version)) { $version = "0.0.0" }

function Require-File([string]$path) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "Missing required file: $path"
    }
}

function Copy-Required([string]$source, [string]$destination) {
    Require-File $source
    Copy-Item -LiteralPath $source -Destination $destination -Force
}

if (-not (Test-Path (Join-Path $release "veyla-engine.exe"))) {
    throw "build-perf\Release\veyla-engine.exe not found. Build the Release target first."
}
if (-not (Test-Path (Join-Path $release "veyla-ai-worker.exe"))) {
    throw "build-perf\Release\veyla-ai-worker.exe not found. Build the AI worker target first."
}

$running = Get-Process veyla,veyla-engine,veyla-ai-worker -ErrorAction SilentlyContinue |
    Where-Object { $_.Path -and $_.Path.StartsWith($dest, [System.StringComparison]::OrdinalIgnoreCase) }
if ($running) {
    throw "Veyla is running from $dest. Close it before packaging."
}
if (Test-Path $dest) {
    Remove-Item -LiteralPath $dest -Recurse -Force
}
New-Item -ItemType Directory -Path $dest -Force | Out-Null
New-Item -ItemType Directory -Path (Join-Path $dest "fonts") -Force | Out-Null

# --- core executable and FFmpeg runtime ------------------------------------
# The Rust/GPUI launcher is the only supported graphical application.
$uiRelease = Join-Path $root "ui\target\release\veyla.exe"
Copy-Required $uiRelease (Join-Path $dest "veyla.exe")
Copy-Required (Join-Path $release "veyla-engine.exe") $dest
Copy-Required (Join-Path $release "veyla-ai-worker.exe") $dest

# Installer/update: the setup executable is built separately by
# tools/build_installer.ps1 and copied into the installed folder by the
# installer itself. It is not part of the payload.
foreach ($dll in @("avcodec-63.dll", "avformat-63.dll", "avutil-61.dll",
                   "swresample-7.dll", "swscale-10.dll")) {
    # Source the runtime from the provisioned SDK, not the build folder: a
    # stale GPL build must never end up in the package.
    Copy-Required (Join-Path $root "third_party\ffmpeg\bin\$dll") $dest
}

# DLSS Super Resolution feature runtime (loaded from the executable folder).
Copy-Required (Join-Path $release "nvngx_dlss.dll") $dest

# Agility SDK runtime: the engine opts in via D3D12SDKVersion/D3D12SDKPath.
# This is a required release dependency, not an optional extra: the DX12/FSR 4
# path cannot start without it.
$agility = Join-Path $root "third_party\agility-sdk\x64\D3D12Core.dll"
New-Item -ItemType Directory -Path (Join-Path $dest "D3D12") -Force | Out-Null
Copy-Required $agility (Join-Path $dest "D3D12\D3D12Core.dll")

# AMD FSR SDK 2.4 signed DLLs (FSR Upscaling 4.1.2/3.1.6 and Frame Generation).
$fsr = Join-Path $root "third_party\amd-fsr\signedbin"
$fsrDest = Join-Path $dest "amd-fsr"
New-Item -ItemType Directory -Path $fsrDest -Force | Out-Null
foreach ($dll in @("amd_fidelityfx_loader_dx12.dll",
                   "amd_fidelityfx_upscaler_dx12.dll",
                   "amd_fidelityfx_framegeneration_dx12.dll")) {
    Copy-Required (Join-Path $fsr $dll) $fsrDest
}
Copy-Required (Join-Path $root "third_party\amd-fsr\docs\license.md") `
    (Join-Path $fsrDest "LICENSE.md")

# --- fonts ------------------------------------------------------------------
$fonts = Join-Path $release "fonts"
if (-not (Test-Path $fonts)) {
    $fonts = Join-Path $root "assets\fonts"
}
Copy-Item -Path (Join-Path $fonts "*") -Destination (Join-Path $dest "fonts") `
    -Recurse -Force

# The executables embed this icon (resource id 1); a loose copy lets a user
# point a manual shortcut at it as well.
Copy-Required (Join-Path $root "assets\app.ico") (Join-Path $dest "app.ico")

# --- licenses and notices ----------------------------------------------------
# Everything in this folder is redistributable with the shipped notice.
$licenses = Join-Path $dest "licenses"
New-Item -ItemType Directory -Path $licenses -Force | Out-Null
Copy-Required (Join-Path $root "assets\fonts\OFL.txt") (Join-Path $licenses "FONTS-OFL.txt")
Copy-Required (Join-Path $root "third_party\amd-fsr\docs\license.md") `
    (Join-Path $licenses "AMD-FSR-LICENSE.md")
Copy-Required (Join-Path $root "third_party\ffmpeg\LICENSE.txt") `
    (Join-Path $licenses "FFmpeg-LGPLv3.txt")
Copy-Required (Join-Path $root "vendor\chiaki-ng\LICENSES\AGPL-3.0-only-OpenSSL.txt") `
    (Join-Path $licenses "chiaki-ng-AGPL-3.0-only-OpenSSL.txt")
$ffmpegLicenseText = Get-Content -LiteralPath (Join-Path $licenses "FFmpeg-LGPLv3.txt") -Raw
if ($ffmpegLicenseText -notmatch "GNU LESSER GENERAL PUBLIC LICENSE") {
    throw "The FFmpeg runtime is not an LGPL build; refusing to package GPL binaries."
}

$ffmpegSource = @"
FFmpeg runtime source

The avcodec-63, avformat-63, avutil-61, swresample-7 and swscale-10 DLLs in
this package are from the BtbN FFmpeg-Builds LGPL shared build for FFmpeg 9.1:

  https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/tag/latest
  asset: ffmpeg-n9.1-latest-win64-lgpl-shared-9.1.zip
  build: n9.1-7-gb19b76de55 (2026-11-30), LGPLv3, shared libraries

The complete corresponding source for FFmpeg 9.1 and the build scripts are
available from https://ffmpeg.org/download.html and
https://github.com/FFmpeg-Builds/FFmpeg-Builds. The DLLs are separate files so
they can be replaced with a compatible build.
"@
Set-Content -LiteralPath (Join-Path $licenses "FFmpeg-SOURCE.txt") -Value $ffmpegSource -Encoding UTF8

$nvidiaNotice = @"
NVIDIA DLSS Super Resolution runtime

nvngx_dlss.dll is an NVIDIA Corporation object-code runtime distributed under
the NVIDIA RTX SDKs License (v. March 14, 2024) as part of this application.
It is not source code and may not be reverse engineered or redistributed
separately. NVIDIA, DLSS and GeForce RTX are trademarks of NVIDIA Corporation.

License: https://github.com/NVIDIA/DLSS/blob/main/LICENSE.txt
"@
Set-Content -LiteralPath (Join-Path $licenses "NVIDIA-DLSS-NOTICE.txt") -Value $nvidiaNotice -Encoding UTF8

$d3d12Notice = @"
Microsoft Agility SDK runtime

D3D12\D3D12Core.dll is the Microsoft Direct3D 12 Agility SDK runtime,
redistributed under Microsoft's terms for the Agility SDK.
"@
Set-Content -LiteralPath (Join-Path $licenses "MICROSOFT-D3D12-NOTICE.txt") -Value $d3d12Notice -Encoding UTF8

$sourceOffer = @"
Source and third-party notices

The Veyla source tree used to build this package is the corresponding source
for the application and for the AGPL-licensed chiaki-ng components. Build the
local archive for this version with:

    powershell -File tools\make_source_package.ps1 -Version $version

It produces Veyla-$version-source.zip and a .sha256 sidecar. Before public
distribution, publish that archive (or a compliant written offer) with the
binaries and keep this notice with them. The project's configured repository
reference is https://github.com/bulinatu/Veyla.

The archive contains the Veyla working-tree snapshot, the pinned chiaki-ng
base, the Veyla chiaki patch, the initialized chiaki third-party sources,
build scripts and notices. The exact chiaki base, patch SHA256 and dependency
pins are recorded in docs/build-reproducibility.md and the archive's
build-info.json. No Sony code, console keys, game content or pairing
credentials are included.

The launcher and installer use GPUI (Apache-2.0) by Zed Industries and Rust
(MIT/Apache-2.0). The installer also uses ring (ISC/Apache-2.0), zip (MIT),
winreg (MIT) and windows-sys (MIT/Apache-2.0).
Fonts are Noto Sans and Noto Sans Display under the SIL Open Font License; the
full text is in FONTS-OFL.txt. FFmpeg is LGPLv3; see FFmpeg-LGPLv3.txt and
FFmpeg-SOURCE.txt. AMD FidelityFX terms are in AMD-FSR-LICENSE.md. NVIDIA DLSS
terms are in NVIDIA-DLSS-NOTICE.txt. chiaki-ng is AGPL-3.0-only-OpenSSL; the
full text is in chiaki-ng-AGPL-3.0-only-OpenSSL.txt.
"@
Set-Content -LiteralPath (Join-Path $licenses "SOURCE-OFFER.txt") -Value $sourceOffer -Encoding UTF8

$aiRuntimeNotice = @"
Optional AI runtime packs

Veyla 3.0.0-beta23 can automatically download two optional upstream runtime
packs after installation. They are not included in Veyla binaries or source:

- NeuralScreen 2.7.0 (NR worker and NVIDIA DLSS Neural Rendering runtime)
  https://github.com/perseval-BLR/NeuralScreen
  Archive: https://github.com/perseval-BLR/NeuralScreen/releases/download/v2.7.0/neuralscreen-v2.7.0-full.zip
  SHA-256: 84b7adc1de71fc0f16ac8dd58be033bd7df91b81b752f066a1de7f63ac7d33c7
  License: PolyForm Strict 1.0.0; NVIDIA runtime files remain NVIDIA property.

- DLSSG-SM86 0.4.2 (frame-generation proxy for RTX 20/30/40 above 2x)
  https://github.com/sdli1995/dlssg_for_sm86
  Archive: https://github.com/sdli1995/dlssg_for_sm86/releases/download/0.4.2/dlssg-release-0.4.2-x64.zip
  SHA-256: 492bbd0c8429af27cf74dabcd51f733c56993d0e2ccf176c503c19ef090b2133
  License: project source MIT; binary kernels and NVIDIA runtime are
  third-party materials, not relicensed by Veyla.

Veyla verifies the exact archive SHA-256 before extracting anything. It does
not redistribute either pack. Users remain responsible for complying with the
upstream licenses and NVIDIA's terms.
"@
Set-Content -LiteralPath (Join-Path $licenses "AI-RUNTIME-NOTICE.txt") `
    -Value $aiRuntimeNotice -Encoding UTF8

Set-Content -LiteralPath (Join-Path $dest "version.txt") -Value $version -Encoding ASCII

# --- MSVC runtime -----------------------------------------------------------
foreach ($dll in @("vcruntime140.dll", "vcruntime140_1.dll", "vcruntime140_threads.dll",
                   "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll",
                   "msvcp140_atomic_wait.dll", "msvcp140_codecvt_ids.dll",
                   "concrt140.dll")) {
    Copy-Required (Join-Path $env:WINDIR "System32\$dll") $dest
}

# --- readme -----------------------------------------------------------------
Copy-Item -LiteralPath (Join-Path $root "scripts\install-ai-runtime.ps1") `
    -Destination (Join-Path $dest "install-ai-runtime.ps1") -Force

$readme = @"
Veyla 3.0.0 beta 22 - Pre-release
=================================

Pre-release notes
-----------------
- The AI Worker owns the entire AI runtime lifecycle, including the optional
  DLSS-G proxy, DLSS Super Resolution, DLSS-G and Neural Rendering
  orchestration.
- Feature status shown in the UI comes from the Worker. Requested, effective,
  maximum and generated frame counts are reported separately; a multiplier is
  never marked active merely because the proxy file exists.
- The modern 0.4.x proxy layout (version.dll, dlssg_sm86.ini and
  dlssg_sm86\) is accepted directly and normalized during import. On this
  machine it armed on an RTX 4090 and a real PS5 stream ran 4x with
  requested=4 effective=4 generated=3. The older winmm-only SM75/SM86 package
  is still excluded on RTX 40.
- 0.4.2 defaults to MaxGeneratedFrames=3 (4x). Set it to 5 for 6x; the Worker
  reports the negotiated maximum and falls back truthfully.
- A P95 readiness budget, need-by deadline extension, a 1 ms base lead, stale
  generated-frame rejection and immediate hung-worker termination improve
  pacing and recovery. The DLSS-G multiplier can change live without a worker
  restart, and an explicit 2x-6x request adapts down/up under deadline pressure.
- Console loss/recovery flags now reset SR/FG history. The decoder carries an
  explicit color contract and refuses unsafe 8-bit conversion of P010/PQ/HLG/
  BT.2020/unknown input; HDR output remains disabled.
- The shared-texture GPU input path is the default for 1080p/1440p DLSS SR +
  DLSS-G (BRP_AI_GPU_INPUT=0 forces CPU). A 30 s real PS5 run submitted 1257
  frames with 1235 GPU inputs; the final 3-slot run used 767 GPU inputs out of
  776 pairs with no transport fallback. 4K stays on CPU because synthetic 4K 6x
  measured a GPU-input regression.
- Runtime import writes a SHA-256/size manifest for every user-supplied runtime
  file; startup reports modified/missing files instead of silently accepting
  them.
- Neural Rendering is optional and independently bypassable. The Worker
  manages its NeuralScreen child, monitors it and never injects the MFG proxy
  into that child. NR remains CPU-transport and is not performance-parity with
  Veyra's SF NR; see docs/51-veyra-parity-matrix.md.
- Optional AI runtimes are downloaded from their official upstream releases
  by the signed dependency manager and merged into <install>\nr\native.
  Existing user files are preserved. A local folder or ZIP can still be
  imported as an offline fallback with:
    powershell -File install-ai-runtime.ps1 -Source <runtime-folder-or-zip>
- Release packaging includes only redistributable runtimes and their notices.
  NeuralScreen and DLSSG-SM86 are fetched from their official releases, not
  bundled by Veyla.
- Real PS5 validation is partial: 1080p -> 1440p, DLSS SR + DLSS-G 4x, about
  120 output fps from a ~30 fps source. The default GPU path ran 776 pairs with
  late p95 0.12 ms and one miss. Long soak, HDR, 4K and RTX 20/30 hardware were
  not available.

What changed in 3.0.0 beta 21
-----------------------------
- The AI Worker owns the proxy and Neural Rendering lifecycle.
- DLSS-G 2x stays on the signed NVIDIA driver runtime; multi-frame requests
  use only a validated user-supplied proxy.
- The Worker reports requested, effective, maximum and generated counts.

What changed in 3.0.0 beta 20
-----------------------------
- Streaming adapts to the link: receive window and compressed queue scale with
  the requested bitrate, queue overflow asks for an IDR off the RTP thread, and
  congestion uses a short EWMA instead of collapsing on one burst.
- Session threads get explicit priorities; diagnostics include queue depth,
  encoded drops and IDR requests; the session summary includes them.
- DLSS SR retries transient NGX init failures. DLSS-G requires SR output.
- Home can warn when Windows power settings are suboptimal. Optimize is
  optional and reversible.

What changed in 3.0.0 beta 19
-----------------------------
- Log level in Settings > Diagnostics offers Error, Warn, Info, Debug and All.
- All records Wi-Fi, ping, frame drops, timing, audio/controller state and the
  full system summary for support logs. Debug/All are opt-in and can cost a few
  frames.

What changed in 3.0.0 beta 18
-----------------------------
- The dock, the selected dock tile and the selected sub-menu pill now use the
  same dark card surface as the rest of the shell: a theme-tinted translucent
  slab, a hairline neutral border, no accent fill and no glow.
- The shape, proportions, spacing and animation are unchanged.
- Everything from beta 17 is included.

What changed in 3.0.0 beta 17
-----------------------------
- AMD FSR upscaling is now a first-class path: FSR 4.1.2 / 3.1.6, a real render
  scale, the full quality ladder, FSR output and RCAS sharpening. The backend
  selector offers Auto, DLSS, FSR 4 and FSR 3.
- FSR Frame Generation runs at 2x in its own DX12 context, paired only with FSR
  upscaling. DLSS-G and FSR-G never mix.
- DLSS-G now presents the generated frame before the real frame it leads to and
  shares one output clock at 1/(N+1). This removes the backward step that made
  frame generation feel worse than none and cuts present jitter.
- 30 fps games in a 60 Hz stream are cleaned up: near-duplicate frames are
  trimmed, slow motion stays motion, and visible drops are reduced.
- The dock is rebuilt with sub-menus above it for Video and Settings, a smooth
  S-curve shape and a quicker, cleaner animation.
- 2x frame generation remains the lowest-latency choice; the real+generated
  cadence runs at 16.7 ms for a 60 fps output.
What changed in 3.0.0 beta 16
-----------------------------
- Generated frames now sit at the right phase. The 2x frame was scheduled on
  top of the next real frame and the 3x-6x frames used N as the denominator;
  all of them now use 1/(N+1) and are timed from the moment the real frame is
  ready, not from the earlier loop timestamp.
- A reset frame is evaluated with count/index 1 and produces no generated
  frame. Driving a reset with the pair's own count poisoned the history: on a
  4x conversion the first interval came back as three copies of the new frame
  and the next interval was out of phase.
- A hard scene cut is detected from the frame residual and resets the
  generator instead of blending two shots.
- Native 3x-6x is enabled on RTX 50 (DLSS 4.5 Multi Frame Generation). Other
  GPUs stay at 2x and the multiplier selector only offers what the GPU can do.
- The `dlssg:` line also reports presented/dropped/late generated frames.

What changed in 3.0.0 beta 15
-----------------------------
- The fast-pan gate has hysteresis. A fast pan holds the repeat mode for a few
  frames, and interpolation resumes only after a short run of small motion, so
  the output no longer alternates between interpolated and repeated frames.
- The gate tolerates a moderate pan (about 18 px per frame) and repeats the
  real frame only on genuinely fast movement. Slow and moderate pans keep the
  optical-flow interpolation.
- Everything from beta 14 is included: the shared NGX/D3D12 session, the
  optical-flow motion, immediate log flushing and the per-second `dlssg:` line.

What changed in 3.0.0 beta 14
-----------------------------
- Native DLSS-G now initializes reliably next to DLSS SR. NGX allows only one
  initialization per process; the generator used to call it again with a
  second D3D12 device and the driver answered OutOfDate, so frame generation
  silently stayed off. DLSS SR and DLSS-G now share one NGX session and one
  device.
- The generator uses its own optical-flow accelerator for camera pans and
  independently moving objects instead of a single screen-wide motion vector.
  The old global estimate is kept as a development fallback.
- A fast camera pan no longer shows warped or double edges. When the frame
  moves too far for a clean interpolation, the real frame is repeated in the
  generated slot, so the 2x cadence stays but nothing is warped.
- The log line is now written every second and includes the output rate and
  the measured shift: `dlssg: process/motion/fps/shown/generated/interp/shift`.
- Log lines are flushed immediately, so a hung or force-closed app no longer
  loses its last diagnostics.
- A 4x/6x request stays stable: the driver's clamped count is kept and the
  feature is not recreated.

What changed in 3.0.0 beta 13
-----------------------------
- Fixed the 5 fps collapse with native DLSS-G. The shell compared the
  requested multiplier with the driver-clamped one, so a 4x/6x selection
  recreated the feature every frame. It now compares the request and keeps the
  driver's clamped count.
- Shared-input views are cached. DLSS SR rotates two output textures; the
  generator and the DX12 surface used to reopen the handles every frame.
- A `dlssg: process/motion/generated` line is written every ~5 s so a slow
  generator can be identified from the log.

What changed in 3.0.0 beta 12
-----------------------------
- Native DLSS-G offscreen output works. Generated frames are no longer black:
  the runtime needs the undocumented Enable.OFA and DLSSG.EnableInterp flags,
  a changing BackbufferFrameID and the CameraFwd* camera basis. The 50 ms wait
  on an event the runtime never signals is gone.
- The Watch window presents the real and generated frames through the DX12
  surface; no external worker, no second window, no SM86 injection.
- Video has no engine motion vectors, so the shell estimates a global screen
  shift from consecutive frames and feeds it as MVecs. Pans interpolate; a
  static camera with only small objects falls back to the real frame.
- 2x is verified on RTX 40. Multi-frame counts above 2x use the driver maximum
  and remain experimental.

What changed in 3.0.0 beta 11
-----------------------------
- Production logging is Info again and is enforced: Debug/All are removed from
  the shell and any leftover diagnostic level falls back to Info. The
  per-second stream line, Wi-Fi sampling and console ping only run at Debug, so
  normal play writes a handful of lines per session and logging cannot cost a
  frame.
- Periodic video stalls with a clean link are still detected and warned about,
  and after three the app shows an actionable hint: maximum Wi-Fi performance,
  disable Wi-Fi 7 MLO/roaming scans, update the driver.
- Repeated stalls buy the same extra buffer as packet loss, so a short gap is
  smoothed instead of shown as a freeze.
- "WlanQueryInterface=5" now explains that Windows Location is required for
  desktop apps to expose Wi-Fi signal.
- The disconnect summary includes the stall count.

What changed in 3.0.0 beta 10
-----------------------------
- Packet loss now buys buffer instead of only dropping: a lost second raises the
  internal queue by one frame (up to 3) so a retransmit can still be shown.
- The Wi-Fi probe is sampled every 5 s during play and always logs its result.
  If the WLAN API fails, the log shows the error code, the adapter/link rate and
  a netsh fallback with SSID/signal/rate.
- The presentation line now includes ICMP ping to the console next to the input
  latency, so a drop can be tied to the link or to the console.
- A disconnect summary reports duration, frames, average/min/max fps, lost
  frames, drops and average bitrate for the whole session.

What changed in 3.0.0 beta 9
----------------------------
- The log now records the actual Wi-Fi association: SSID, BSSID, RSSI (dBm),
  signal quality, RX/TX link rate, channel, band, PHY and adapter name, at
  session start and whenever it changes during play.
- A session line records the effective settings (fps, buffer, bitrate, decoder,
  vsync, poll rate, SR, FG, display refresh), so a report is self-contained.
- Warnings now fire only on real trouble (lost/dropped frames, decode over
  40 ms, source rate collapse). Normal Wi-Fi arrival outliers no longer produce
  a warning every few seconds while the picture is fine.
- An idle session reports 0 source fps instead of a slowly decaying value, and
  "disconnected" is logged once.

What changed in 3.0.0 beta 8
----------------------------
- Frame buffer 0 now adapts too. On a clean link it stays at 0 as before; when
  a burst would force a drop, it buys one frame of slack (up to 3) and only
  gives it back after 10 s without a drop. Lowest-latency mode is no longer the
  first to stutter on Wi-Fi.
- Frame buffer 0 also presents with vsync off (tearing) for the lowest
  control-to-image delay. Buffer 1+ keeps the Vsync switch as set.
- The log's buffer field now reports the real ordered depth (0 when calm), and
  the presentation line includes the measured input-to-first-frame latency.
- The beta 7 adaptive buffer for 1+ is unchanged.

What changed in 3.0.0 beta 7
----------------------------
- The frame buffer now adapts to a bursty link instead of dropping frames. When
  frames arrive in a burst and the queue would overflow, the session raises its
  internal buffer by one (up to 3) and only gives the latency back after 10 s
  without a drop. Wi-Fi jitter no longer turns into stutter.
- Optimize sets frame buffer 1 on Wi-Fi and 0 on a cable. 0 stays the explicit
  lowest-latency mode.
- The periodic presentation log line now includes the active link type.
- The beta 6 diagnostic log ("All" level) is unchanged.

What changed in 3.0.0 beta 6
----------------------------
- Settings > System > Logging has a new "All" level, next to Error / Warn /
  Info / Debug. It records everything the app and the stream can report.
- Stream diagnostics now reach next.log: connect/start/failure events, one line
  per second with fps, lost frames, decode time, queue, buffer drops, arrival
  jitter and bitrate, plus presentation stats (shown fps, age, cadence, misses).
- Decoder, DX12 surface, DLSS/FSR/DLSS-G failures and shell/engine bridge
  messages are written to the same log instead of a stderr no GUI build shows.
- Log lines include the date, and the file rotates at 8 MiB.
- The update panel from beta 5 is unchanged: full readable notes, buttons
  inside the card, and a link to the GitHub release.

What changed in 3.0.0 beta 5
----------------------------
- The update panel shows the whole patch note. The card grows with the text
  instead of clipping it to one line, and Download / Check now stay inside the
  card at every window size.
- Release notes are plain, readable text in the app: headings and markdown
  symbols are stripped, and the friendly summary written for the app is shown.
- See full patch notes on GitHub opens the release page in the browser.
- Frame generation stays paired with its upscaler (beta 4 rule).

What changed in 3.0.0 beta 4
----------------------------
- Frame generation is locked to its own upscaler: DLSS-G only runs with DLSS
  Super Resolution, FSR-G only with FSR. The incompatible choice is visible in
  the list but blocked, so it is always either 0 frame generation or the
  generator of the selected family - never a mix.
- Old settings files and profiles that carry a mixed pair (for example FSR SR
  with DLSS-G) are cleaned on load: the generator is dropped and the picture
  stays on Super Resolution.
- FSR-G now runs in its own DX12 context at 2x, paired only with FSR
  upscaling. It uses the global motion estimate for pans and FSR optical flow
  when no reliable vector exists; it never touches NGX or the DLSS-G proxy.
- The beta 3 picture fix is included: native DLSS-G offscreen output remains
  disabled, so the Watch window cannot go black with audio.

What changed in 3.0.0 beta 3
----------------------------
- Native DLSS-G offscreen output is disabled. The 310.9 runtime does not write
  its interpolated texture without the swapchain path and produced black
  generated frames; beta 3 keeps the picture on DLSS/FSR Super Resolution.
  Frame generation returns with the swapchain integration in a later beta.
- The real DLSS-G frame is copied explicitly, so the picture is never black
  even when the generator is probing.

What changed in 3.0.0 beta 2
----------------------------
- AMD FSR upscaling has its own quality ladder: Native AA, Quality (1.5x),
  Balanced (1.7x), Performance (2x) and Ultra Performance (3x), plus RCAS
  sharpness. The DLSS preset list is hidden while FSR is selected, and the FSR
  controls are hidden while DLSS is selected.
- The FSR render scale is real: the decoded frame is downscaled to the selected
  input size and FSR reconstructs it at the output size (1080p/1440p/4K or the
  window).

What changed in 3.0.0 beta 1
----------------------------
- AMD FSR is now a first-class upscaler: FSR Upscaling 4.1.2 on Radeon RX
  6000/7000/9000 and FSR 3.1.6 everywhere else, selected from Upscaling.
- The Watch surface is pure Direct3D 12. DLSS Super Resolution, FSR upscaling
  and DLSS Frame Generation run in-process on the DX12 device; the old external
  frame-generation worker and the SM86 DLL injection are gone.
- Frame generation and neural rendering are DX12 only. Upscaling supports both
  DX11 and DX12.
- DLSS-G no longer has the 1440p worker cap. 2x works on RTX 40; RTX 50 can use
  the driver's multi-frame count.
- The Agility D3D12 runtime ships in D3D12\D3D12Core.dll, so the engine can use
  shader model 6.6 and the newest FSR providers.
- The FSR SDK 2.4 signed runtimes ship in amd-fsr\.
- Frame repeats are no longer re-presented at 60 fps when the console sends
  30 fps content.

Run veyla.exe. No console window, no background service.

What changed in 2.7.1
---------------------
- The window no longer stays above other applications: any inherited
  always-on-top flag is cleared at startup and whenever the control center
  closes.
- The first-run "Set up your PS5" chip sits centred just above the dock instead
  of under the logo, so it is harder to miss.

What changed in 2.7.0
---------------------
- New users can set up a console inside the app: a "Set up your PS5" chip under
  the logo opens Settings > Pairing, with LAN discovery, PIN pairing and the PSN
  account link. Before 2.7.0 there was no setup screen at all and pairing had to
  be done in the previous C++ shell (Streaming > Console).
- The chip only appears while no console is paired.

What changed in 2.6.2
---------------------
- Navigation moved to a dock at the bottom of the window, with icons and
  labels; the top bar is gone and the window buttons float in place.
- Updates are delivered as a delta: update.exe carries only the files that
  changed, instead of the whole application.
- The updater writes %TEMP%\veyla-update.log, retries when a file is still
  locked, and relaunches the existing build if it cannot apply a patch instead
  of leaving no window at all. A failure also shows up in the app on next start.
- The control center no longer squeezes row text: the Passes hint is a hint, and
  sliders sit under their label.
- F10 opens the control center even before connecting.

What changed in 2.6.1
---------------------
- Wi-Fi: Optimize detects the link and uses 30 Mbps instead of 100 Mbps, and
  keeps frame generation off there, so the access point stops queueing.
- Decode queue is capped at 2 frames with frame buffer 0 (was 6); a slow decode
  can no longer add up to 100 ms of backlog.
- Optimize retries the device list and falls back to the status snapshot, so it
  no longer fails with "the engine did not report hardware".
- The update repository is no longer written empty, which used to make
  "Check now" fail with "Set a GitHub repository first".

What changed in 2.6
-------------------
- The product is now Veyla. Window titles, the shell header, About, the updater
  and the executables use the new name; settings and pairings are untouched
  because they still live in %APPDATA%\BetterRemotePlayNext.
- New icon and logo: a violet-to-indigo tile with a bold V, identical in the
  taskbar and in the shell header.
- Updates come from GitHub Releases. The shell checks at launch and Advanced >
  Updates shows the same card; the update installs silently and reopens Veyla.
- Saved profiles are capped at 12, can be deleted (Delete then Confirm), and
  the Home card shows "n / 12" and scrolls instead of growing forever.
- PS4 is detected and paired, but video is PS5-only for now: the stream is
  HEVC, and PS4 Remote Play is H.264.

What changed in 2.5
-------------------
- The shell now picks a profile from the actual machine: first launch optimizes
  once, and Advanced > System > Optimize runs it again on demand. It reads the
  GPU, the DLSS runtimes and the primary display, then sets the source (1080p60,
  buffer 0), the output, VSync/VRR and the AI stages (DLSS-G 2x + SR, or DLSS SR
  alone) accordingly.
- Upscaling, Frame Gen and Neural Rendering have separate pages; the Neural tab
  exposes every parameter of the NGX feature-18 worker (style, intensity, local
  tone, local structure, skin structure, passes, work scale, UI correction, auto
  mask) as sliders with editable numbers. Passes go up to 20 normally.
- "Use at your own risk" at the bottom of the Neural page lifts every neural
  limit to a hard 9999 (sliders and typed values).
- The in-game control center has a Neural tab and remembers the tab you were on
  while the game session lasts (it resets on disconnect).
- All cards on all pages share one frost look: translucent over the aurora, a
  hairline border and a soft gaussian rim.
- Latency work: buffer 0, 60 fps, DLSS-G 2x; the DLSS SR "Max" preset now
  actually initializes (it used to disable SR silently).

What changed in 2.0
-------------------
- New shell built in Rust with GPUI, the GPU-accelerated UI framework the new
  Discord client is being ported to (same platform family: Rust + GPUI).
- Inter for text and JetBrains Mono for numbers, at larger sizes than 1.2.
- Animated violet aurora backdrop, boot animation, and a real connect animation
  driven by the engine state, not a fake timer.
- Top navigation with a Basic/Advanced switch. Every setting from 1.2 is here,
  grouped by concern, and still stored in the same next-settings.json.
- The in-stream control center (F10) is now a second GPUI window docked to the
  chosen side, with live telemetry, SR/FG/stream/audio/pad controls and the
  same visual language as the shell. The compact stats card and the disconnect
  banner stay in the engine so they keep working with the panel closed.
- Audio endpoints, displays and GPU adapters are listed live and picked from
  a dialog; nothing has to be typed by index.
- Text size 90-125%, and settings apply about 350 ms after the last edit
  (Apply still forces it immediately).
- Saved profiles from the engine store are listed on Home and in the control
  center, with Apply and Save current.
- Ctrl+1..9 and Ctrl+0 switch tabs, Ctrl+Enter connects.
- The stream window and all media work stay in the C++ engine. The shell
  minimizes itself while you play so it cannot add composition jitter.

Executables
-----------
- veyla.exe: the only supported graphical launcher (Rust/GPUI). Start here.
- veyla-engine.exe: headless stream engine, started by the launcher with
  --engine --bridge-port. Do not run it by hand.
- veyla-ai-worker.exe: disposable per-session AI worker. The engine starts and
  terminates it automatically; do not run it by hand.
- veyla-setup.exe: the unified installer is copied into this folder on
  install. It owns repair and uninstall; do not run it from the payload.

Uninstall
---------
- Use Windows Settings > Installed apps > Veyla > Uninstall, or run
  veyla-setup.exe --mode=uninstall --dir="<this folder>".
- Settings, profiles and pairing data are kept by default. The uninstaller
  can remove %APPDATA%\BetterRemotePlayNext when explicitly selected.

First run
---------
1. Windows may ask to allow veyla-engine.exe on the network. Click Allow:
   the console discovery and the video/control streams need it. The shell
   itself only talks to the engine over 127.0.0.1.
2. Home shows the configured console. Connect & Play signs in to the PS5 and
   opens the stream automatically.
3. Esc arms disconnect (banner), Esc again disconnects. F10 opens the
   side-docked control center. Alt+F4 leaves the stream.

Connection and pairing
----------------------
- The address and credentials are read from
  %APPDATA%\BetterRemotePlayNext (the same file the 1.2 shell used), so an
  existing pairing keeps working.
- If the console is missing: Stream > Address. Pairing uses the 8-digit code
  from the PS5 under Settings > System > Remote Play > Link Device.

Video and AI
------------
- Streaming: resolution, fps, codec, decoder, bitrate, frame buffer, HDR.
- Video: output resolution, render target, VSync, VRR, colour space,
  sharpening, display, bit depth, fullscreen on play.
- Neural: DLSS Super Resolution (including DLAA), temporal history, DLSS
  Frame Generation (2x with the driver runtime; higher counts only when the
  optional runtime is installed), occlusion and motion safety.
- DLSS-G 2x uses the signed NVIDIA driver runtime. 3x-6x and Neural Rendering
  need a separately installed NeuralScreen runtime; the package does not ship
  it. The UI labels them unavailable until that runtime is present and never
  claims they are active without it.
- When the runtime is installed, DLSS 5 Neural Rendering runs in video mode
  through the vendor NGX feature-18 worker: synthetic depth/motion, history
  reset each frame, about 10 ms at 1080p. It enhances lighting and material
  detail but cannot invent scene structure without the game's albedo, normals
  and camera matrices. HDR frames bypass it (8-bit worker).

Audio, controller, overlay
--------------------------
- Audio: device, buffer, volume, mute.
- Controller: DualSense haptics, adaptive triggers, rumble, lightbar, poll rate
  125/250/500/1000 Hz.
- Overlay: side (left/right), vertical anchor, scale, opacity, refresh interval,
  compact mode and which sections are shown. F10 toggles the GPUI control
  center; the compact stats card is the engine-side fallback.

Requirements
------------
- Windows 10/11 64-bit.
- A PS5 or PS4 on the same LAN with Remote Play enabled.
- Optional: an NVIDIA RTX GPU for DLSS SR and DLSS Frame Generation. Without
  one the app still streams and upscales.

Updating
--------
- Use Settings > Updates inside Veyla. Veyla verifies the signed setup,
  downloads it to a staging folder, closes the engine and launches the same
  installer in update mode. The installer preserves settings and profiles,
  verifies every file and rolls back on failure.
- The downloaded file is Veyla-<version>-setup.exe; the .sig file is its
  signed hash metadata. Do not run an unsigned setup.
- The standalone zip is a development/portable copy; the setup executable is
  the supported installation path.

Your profile
------------
%APPDATA%\BetterRemotePlayNext holds next-settings.json, session.json and the
profiles folder. A legacy %APPDATA%\BetterRemotePlay profile, when present, is
read once and imported; it is never overwritten. Neither folder is copied into
this package, and this build contains no pairing credentials.

Runtimes
--------
- FFmpeg LGPLv3 DLLs for video/audio decoding (licenses\FFmpeg-*.txt).
- fonts\ for the engine's own text rendering (licenses\FONTS-OFL.txt).
- nvngx_dlss.dll for DLSS Super Resolution (licenses\NVIDIA-DLSS-NOTICE.txt).
- amd-fsr\ for AMD FidelityFX Super Resolution (licenses\AMD-FSR-LICENSE.md).
- chiaki-ng is linked into the engine under AGPL-3.0-only-OpenSSL
  (licenses\chiaki-ng-AGPL-3.0-only-OpenSSL.txt). The corresponding source is
  the separate source archive described in licenses\SOURCE-OFFER.txt.
- Neural Rendering and DLSS-G above 2x are provisioned automatically by the
  signed dependency manager from the official NeuralScreen and DLSSG-SM86
  releases. Veyla does not redistribute those runtimes; the exact release
  archives and SHA-256 values are recorded in licenses\AI-RUNTIME-NOTICE.txt.
  Without them the app uses DLSS-G 2x from the NVIDIA driver when available,
  and reports Neural Rendering as unavailable instead of faking it.
- The app is not affiliated with Sony Interactive Entertainment.

Brand
-----
Veyla is the product name. BetterRemotePlay is the original project name and
remains a trademark of its author; it is kept in compatibility paths such as
%APPDATA%\BetterRemotePlayNext. All code and branding in this package are
original work.

Credits
-------
GPUI by Zed Industries (Apache-2.0). Inter and JetBrains Mono under the SIL
Open Font License.
"@
Set-Content -LiteralPath (Join-Path $dest "README.txt") -Value $readme -Encoding UTF8

# --- optional AI runtime ----------------------------------------------------
# NeuralScreen and the SM86 proxy are not redistributed by this project. A
# written redistribution grant must be present before a package may include
# them. Without that marker, the engine's runtime-import workflow is the only
# supported path.
$aiRedistributable = Test-Path -LiteralPath `
    (Join-Path $root "third_party\neuralscreen\REDISTRIBUTION_OK") -PathType Leaf
$aiSource = Join-Path $root "third_party\neuralscreen\native"
if ($aiRedistributable -and (Test-Path -LiteralPath $aiSource -PathType Container)) {
    $aiDest = Join-Path $dest "nr\native"
    New-Item -ItemType Directory -Path $aiDest -Force | Out-Null
    Get-ChildItem -LiteralPath $aiSource -Recurse -File |
        Where-Object {
            $_.Name -notlike '*.bak' -and
            $_.Name -notlike '*.log' -and
            $_.DirectoryName -notmatch '\\logs$'
        } |
        ForEach-Object {
            $relative = $_.FullName.Substring($aiSource.Length).TrimStart('\', '/')
            $target = Join-Path $aiDest $relative
            New-Item -ItemType Directory -Path (Split-Path -Parent $target) -Force |
                Out-Null
            Copy-Item -LiteralPath $_.FullName -Destination $target -Force
        }
    Set-Content -LiteralPath (Join-Path $aiDest "VEYLA-REDISTRIBUTION.txt") `
        -Value "Included under written redistribution permission." -Encoding UTF8
}

# --- RC package integrity ---------------------------------------------------
# The package must not contain retired launchers, user-supplied runtimes or
# developer-only probes. Fail instead of silently shipping them.
$forbidden = @()
foreach ($pattern in @("veyla-classic.exe", "veyla-legacy.exe", "veyla-engine-*.exe",
                       "brp.exe", "brpnext.exe", "brpnext-engine.exe",
                       "*.pdb", "*.lib", "*.exp")) {
    $forbidden += Get-ChildItem -LiteralPath $dest -Recurse -File -Filter $pattern `
        -ErrorAction SilentlyContinue
}
foreach ($dir in @("nvidia-vfx")) {
    $path = Join-Path $dest $dir
    if (Test-Path -LiteralPath $path) {
        $forbidden += Get-Item -LiteralPath $path
    }
}
$nrPath = Join-Path $dest "nr"
if ((Test-Path -LiteralPath $nrPath) -and -not $aiRedistributable) {
    $forbidden += Get-Item -LiteralPath $nrPath
}
if ($forbidden.Count -gt 0) {
    throw ("RC package contains forbidden entries: " +
           (($forbidden | ForEach-Object { $_.FullName }) -join ", "))
}
foreach ($required in @("veyla.exe", "veyla-engine.exe", "veyla-ai-worker.exe",
                        "version.txt", "README.txt", "install-ai-runtime.ps1",
                        "D3D12\D3D12Core.dll",
                        "amd-fsr\amd_fidelityfx_loader_dx12.dll",
                        "amd-fsr\amd_fidelityfx_upscaler_dx12.dll",
                        "amd-fsr\amd_fidelityfx_framegeneration_dx12.dll",
                        "vcruntime140.dll", "vcruntime140_1.dll", "msvcp140.dll",
                        "licenses\FFmpeg-LGPLv3.txt", "licenses\FFmpeg-SOURCE.txt",
                        "licenses\AMD-FSR-LICENSE.md",
                        "licenses\NVIDIA-DLSS-NOTICE.txt",
                        "licenses\chiaki-ng-AGPL-3.0-only-OpenSSL.txt",
                        "licenses\SOURCE-OFFER.txt",
                        "licenses\AI-RUNTIME-NOTICE.txt")) {
    if (-not (Test-Path -LiteralPath (Join-Path $dest $required))) {
        throw "RC package is missing $required"
    }
}

# --- zip --------------------------------------------------------------------
$suffix = ""
$zip = Join-Path $distRoot "Veyla-$version-standalone$suffix.zip"
if (-not $NoZip) {
    if (Test-Path $zip) {
        Remove-Item -LiteralPath $zip -Force
    }
    Push-Location $distRoot
    try {
        & tar.exe -a -c -f $zip "Veyla"
        if ($LASTEXITCODE -ne 0) {
            throw "tar failed while creating $zip"
        }
    } finally {
        Pop-Location
    }
}

$size = (Get-ChildItem -LiteralPath $dest -Recurse -File | Measure-Object Length -Sum).Sum
Write-Host ("Package: {0}" -f $dest)
Write-Host ("Size:    {0:N1} MB" -f ($size / 1MB))
if (-not $NoZip) {
    Write-Host ("Zip:     {0}" -f $zip)
}
Write-Host "No session.json or personal pairing data was copied."
