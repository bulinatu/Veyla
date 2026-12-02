# Known limitations - 3.0.0-beta21

## Pre-release (3.0.0-beta21)

- **The SM75/SM86 proxy is only usable on RTX 20/30.** The recovered package
  does not contain Ada/SM89 kernels. On this RTX 4090 test machine the proxy
  backend refused `CreateFeature` with `0xBAD0000B`; Beta21 therefore excludes
  RTX 40 by default and keeps the official 2x runtime. The RTX 30 proxy path
  is implemented and gated, but no RTX 30 hardware was available for an actual
  3x-6x output validation in this environment. Do not infer 4x/6x from the
  selector alone.
- **The worker is the authority.** The UI reports requested, effective,
  maximum and generated counts from `veyla-ai-worker.exe`. A mapped proxy that
  did not load `sm86_backend.dll` is reported as not ready and the Worker is
  relaunched on official 2x.
- **NeuralScreen remains user-supplied.** Its PolyForm Strict license does not
  permit redistribution. The package contains no NR worker/DLL or proxy files;
  `runtime-import` / `scripts/install-ai-runtime.ps1` provide the guided import.
  NR was active in a four-frame synthetic Worker probe, not in a real stream.
- **No real PS5 streaming validation was performed for Beta21.** The published
  package is ready for controlled hardware validation, not a claim of a
  completed live-session test.
- **Authenticode signing remains pending.** No trusted code-signing certificate
  was available; the setup is RSA-signed for the Veyla updater but not
  Authenticode-trusted.
- **AGPL source publication remains required** with the binaries. The source
  archive is built and hashed before publication.


- **Neural Rendering runtime is not bundled.** NeuralScreen's worker and
  `nvngx_dlssnr.dll` are licensed under PolyForm Strict 1.0.0 (noncommercial,
  no redistribution without permission) and the NR DLL is a signature-mismatched
  310.8 build. The app keeps the capability when a user installs a runtime and
  points `BRP_NR_DIR` at it; otherwise the UI reports NR as unavailable. DLSS-G
  2x still uses the signed NVIDIA driver runtime.
- **DLSS-G above 2x needs the optional SM86 proxy.** It is user-supplied for
  the same reason; the package does not include it, so the multiplier stays at
  the driver-supported 2x.
- **FSR SR worker is probe-validated, not AMD-end-to-end validated.** No AMD
  hardware was available. FSR-G remains in-process.
- **Optical Flow is blocked on driver 32.0.16.2124** by an NVIDIA runtime
  `Close()` failure; the global-motion fallback is used.
- **First enhanced frame** still pays roughly 0.5 s of NGX warm-up in the
  measured session; steady-state latency is at the Phase 2.7 reference.
- **Authenticode signing remains pending.** No trusted code-signing certificate
  was available. The setup and payload executables are validly signed by the
  Veyla release RSA key but are `NotSigned` to Windows; SmartScreen may warn.
  See `docs/31-release-signing.md`.
- **AGPL source publication remains pending.** The local source archive and
  `.sha256` sidecar are prepared and verified, but public distribution must
  publish them (or a compliant written offer) with the binaries.
- **Active-stream update protection is validated.** On a live PS5 session the
  update card and download remained available, Install was rejected with
  "Disconnect before installing the update", no setup process started, and the
  stream continued. After disconnect, the isolated staging install accepted the
  update and restarted at beta21.
- **Protected custom installation paths** require a writable destination or a
  manual administrator launch; automatic UAC relaunch is not implemented.
- **Standalone ZIP is optional.** It is a portable payload copy, not the
  supported install/update path; use the signed setup for installation,
  updates, repair and uninstall.

## Inputs that do not exist in a video stream

DLSS Frame Generation is an engine feature. A Remote Play frame is a finished
2D image: no depth buffer, no game motion vectors, no jitter or camera
matrices. The closed NeuralScreen worker feeds the DLSS-G runtime **flat depth
and optical-flow-estimated motion**. Generated frames therefore are not
bit-identical to a game's native DLSS-G and can show warping, HUD edges and
disocclusion artifacts. The application labels this as the experimental
flat-depth path.

## Frame generation rates

- DLSS-G 2x is the clean cadence.
- 3x-6x require the user-supplied SM86 proxy; at 60 fps input the worker lands
  near 150-165 generated fps, between display refreshes.
- 4x from a 30 fps source asks for 120 but measured ~94 fps with late generated
  frames in this environment. It is not offered as the smooth path.
- RIFE 4.25 Lite performs one midpoint per pair and is only used below 45 fps.
  It cannot generate two frames per source at 60 fps within the latency budget.

## Remote Play protocol

- The console's encoder exposes 1920x1080 HEVC. 1440p/2160p are client-side
  processing targets, not stream resolutions.
- Codec selection, HDR streaming and console-side bitrate behaviour are
  controlled by the console. The app sets the requested bitrate and fps only.
- PS5 sessions may remain occupied for ~30 s after a forced process kill.

## Presentation

- Borderless fullscreen is a DWM-composited window, not exclusive fullscreen.
  Exclusive mode cannot host the DLSS-G worker window above the video.
- HDR output, monitor mode switching and per-adapter selection are not part of
  1.0.
- V-Sync is applied to the parent presentation. DLSS-G's own presenter is paced
  by its compositor (latency 1), which is not configurable from this client.

## Validation not possible here

- True 4K/60 game validation: the reference display is 2560x1440 and the game
  content used for testing is 30 fps.
- Multi-hour soak, RTX 5080 second-machine pass, HDR display, and secondary
  monitor fullscreen were not available in this session.
- 120 fps output was verified on the 1080p worker path; 1440p DLSS-G is limited
  by the worker to about 100 generated fps.
