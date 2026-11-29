# Builds a self-contained BetterRemotePlay folder (and zip) from build/Release.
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
    if ($cmakeText -match "project\s*\(\s*BetterRemotePlay\s+VERSION\s+([0-9.]+)") {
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

if (-not (Test-Path (Join-Path $release "veyla-legacy.exe"))) {
    throw "build-perf\Release\veyla-legacy.exe not found. Build the Release target first."
}

$running = Get-Process veyla,veyla-engine,veyla-classic,veyla-legacy,brp,brpnext,brpnext-engine -ErrorAction SilentlyContinue |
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
Copy-Required (Join-Path $release "veyla-legacy.exe") (Join-Path $dest "veyla-legacy.exe")
# 2.0 shell (Rust/GPUI) plus the headless engine it starts.
$uiRelease = Join-Path $root "ui\target\release\veyla.exe"
Copy-Required $uiRelease (Join-Path $dest "veyla.exe")
Copy-Required (Join-Path $release "veyla-engine.exe") $dest
Copy-Required (Join-Path $release "veyla-classic.exe") (Join-Path $dest "veyla-classic.exe")

# Updater: lets a small patch zip replace only the files that changed.
$updater = Join-Path $release "brp_update.exe"
if (Test-Path -LiteralPath $updater) {
    Copy-Item -LiteralPath $updater -Destination (Join-Path $dest "update.exe") -Force
}
foreach ($dll in @("avcodec-63.dll", "avformat-63.dll", "avutil-61.dll",
                   "swresample-7.dll", "swscale-10.dll")) {
    Copy-Required (Join-Path $release $dll) $dest
}

# DLSS Super Resolution feature runtime (loaded from the executable folder).
Copy-Required (Join-Path $release "nvngx_dlss.dll") $dest

# Agility SDK runtime: the engine opts in via D3D12SDKVersion/D3D12SDKPath.
$agility = Join-Path $root "third_party\agility-sdk\x64\D3D12Core.dll"
if (Test-Path -LiteralPath $agility) {
    New-Item -ItemType Directory -Path (Join-Path $dest "D3D12") -Force | Out-Null
    Copy-Item -LiteralPath $agility -Destination (Join-Path $dest "D3D12") -Force
}

# AMD FSR SDK 2.4 signed DLLs (FSR Upscaling 4.1.2/3.1.6 and Frame Generation).
$fsr = Join-Path $root "third_party\amd-fsr\signedbin"
if (Test-Path -LiteralPath $fsr) {
    $fsrDest = Join-Path $dest "amd-fsr"
    New-Item -ItemType Directory -Path $fsrDest -Force | Out-Null
    foreach ($dll in @("amd_fidelityfx_loader_dx12.dll",
                       "amd_fidelityfx_upscaler_dx12.dll",
                       "amd_fidelityfx_framegeneration_dx12.dll")) {
        Copy-Required (Join-Path $fsr $dll) $fsrDest
    }
    $license = Join-Path $root "third_party\amd-fsr\docs\license.md"
    if (Test-Path -LiteralPath $license) {
        Copy-Item -LiteralPath $license -Destination (Join-Path $fsrDest "LICENSE.md") -Force
    }
}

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

# --- NeuralScreen NR + DLSS FG worker --------------------------------------
$native = Join-Path $root "third_party\neuralscreen\native"
$nrNative = Join-Path $dest "nr\native"
New-Item -ItemType Directory -Path $nrNative -Force | Out-Null

foreach ($file in @("nvngx.dll", "nvngx.dll_ns-forwarder.dll", "nvngx_dlssnr.dll",
                    "nvngx_dlssg.dll", "Spout.dll", "SpoutDX.dll")) {
    Copy-Required (Join-Path $native $file) $nrNative
}

$fg = Join-Path $native "fg"
$fgDest = Join-Path $nrNative "fg"
New-Item -ItemType Directory -Path $fgDest -Force | Out-Null
Copy-Required (Join-Path $fg "winmm.dll") $fgDest
# The engine already imports the system winmm.dll, so the proxy is mapped from
# a uniquely named copy. It still resolves dlssg_sm86 next to itself.
Copy-Required (Join-Path $fg "winmm.dll") (Join-Path $fgDest "veyla_fg_proxy.dll")
Copy-Required (Join-Path $fg "dlssg_sm86.ini") $fgDest

$sm86 = Join-Path $fg "dlssg_sm86"
$sm86Dest = Join-Path $fgDest "dlssg_sm86"
foreach ($sub in @("runtime", "backend", "kernels", "logs")) {
    New-Item -ItemType Directory -Path (Join-Path $sm86Dest $sub) -Force | Out-Null
}
Copy-Required (Join-Path $sm86 "runtime\nvngx_dlssg.dll") (Join-Path $sm86Dest "runtime")
Copy-Required (Join-Path $sm86 "backend\sm86_backend.dll") (Join-Path $sm86Dest "backend")
Copy-Required (Join-Path $sm86 "kernels\fg_kernels.dll") (Join-Path $sm86Dest "kernels")

# --- optional NVIDIA VFX runtime (legacy VFG only) --------------------------
$vfx = Join-Path $root "third_party\nvidia-vfx\runtime"
if (Test-Path $vfx) {
    $vfxDest = Join-Path $dest "nvidia-vfx\runtime"
    Copy-Item -LiteralPath $vfx -Destination $vfxDest -Recurse -Force
    # VSR was removed from the client; do not ship its model/runtime.
    foreach ($vsrOnly in @("nvngx_vsr.dll", "nvVFXVideoSuperRes.dll")) {
        Remove-Item -LiteralPath (Join-Path $vfxDest $vsrOnly) -Force `
            -ErrorAction SilentlyContinue
    }
}

# --- MSVC runtime -----------------------------------------------------------
foreach ($dll in @("vcruntime140.dll", "vcruntime140_1.dll", "vcruntime140_threads.dll",
                   "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll",
                   "msvcp140_atomic_wait.dll", "msvcp140_codecvt_ids.dll",
                   "concrt140.dll")) {
    $path = Join-Path $env:WINDIR "System32\$dll"
    if (Test-Path $path) {
        Copy-Item -LiteralPath $path -Destination $dest -Force
    }
}

# --- readme -----------------------------------------------------------------
$readme = @"
Veyla 3.0.0 beta 18 - standalone build
=======================================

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

Run veyla.exe. No installer, no console window, no background service.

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
  be done in veyla-classic.exe (Streaming > Console).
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
- veyla.exe: the shell (Rust/GPUI). Start here.
- veyla-engine.exe: headless stream engine, started by the shell with
  --engine --bridge-port. Do not run it by hand.
- veyla-classic.exe: the previous C++ shell, kept as a fallback.
- veyla-legacy.exe: the original 0.5 reference shell.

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
  Frame Generation 2x/3x/4x, occlusion and motion safety.
- Neural Render is the real depth + optical-flow path. Until its runtime is
  installed the toggles are labelled and do not claim to be active.
- DLSS 5 Neural Rendering runs in video mode through the vendor NGX feature-18
  worker: synthetic depth/motion, history reset each frame, about 10 ms at
  1080p. It enhances lighting and material detail but cannot invent scene
  structure without the game's albedo, normals and camera matrices. HDR frames
  bypass it (8-bit worker). Turn it on under Neural; recommended at 30 fps.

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
- Close the app, extract the patch into this folder and run update.exe. It
  copies only changed files, removes obsolete ones, writes version.txt and
  starts the app again.
- Use the full standalone zip for a clean install.

Your profile
------------
%APPDATA%\BetterRemotePlay holds the legacy profile and session.json for
brp.exe. %APPDATA%\BetterRemotePlayNext holds the Next settings. Neither is
copied into this folder, and this build contains no pairing credentials.

Runtimes
--------
- FFmpeg DLLs for video/audio decoding.
- fonts\ for the engine's own text rendering.
- nr\native\ for the NeuralScreen NGX worker (DLSS NR and DLSS-G presenter).
- nvngx_dlss.dll for DLSS Super Resolution.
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
