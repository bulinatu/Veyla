# Known limitations - 3.0.0-beta23

## Pre-release (3.0.0-beta23)

- **RTX 40 needs the modern 0.4.x proxy layout.** The older winmm-only
  SM75/SM86 package has no Ada/SM89 kernels and its backend refused
  `CreateFeature` with `0xBAD0000B` on this RTX 4090. The 0.4.2 package that
  ships `version.dll` and the newer PTX route armed on the same GPU: the
  synthetic worker probe returned 2/3/4/5 generated frames for 3x-6x, and a
  real PS5 stream ran 4x with `requested=4 effective=4 generated=3`. RTX 40 is
  enabled only when that modern layout validates. RTX 20/30 execution remains
  hardware-blocked here because no such GPU is present.
- **The proxy's INI caps the multiplier.** 0.4.2 defaults to
  `MaxGeneratedFrames=3` (4x). Set it to `5` (or use the supplied configurator)
  before requesting 6x; the Worker reports the negotiated maximum and falls
  back truthfully when the runtime refuses the request.
- **The worker is the authority.** The UI reports requested, effective,
  maximum and generated counts from `veyla-ai-worker.exe`. A mapped proxy that
  did not load `sm86_backend.dll` is reported as not ready and the Worker is
  relaunched on official 2x.
- **NeuralScreen is downloaded, not redistributed.** The signed dependency
  manager fetches the official NeuralScreen 2.7.0 release, verifies its pinned
  SHA-256, and installs the NR worker/runtime into `nr\native`. Its PolyForm
  Strict license still does not permit Veyla to bundle those files. Offline
  provisioning needs a locally supplied pack. NR was active in the Worker probe
  on RTX 4090; a real PS5 stream was not rerun in this Beta23 packaging pass.
- **Real PS5 validation is partial.** Beta22 was exercised against a live PS5
  at 1920x1080 → 2560x1440 with DLSS SR + DLSS-G 4x through the 0.4.2 proxy:
  the Worker reported `requested=4 effective=4 max=6 generated=3`, the engine
  displayed around 120 fps from a ~30 fps source, and captured pairs contained
  three generated frames per real frame. A final-code CPU run measured
  `late p95 0.38 ms`, `ready_late p95 0.12 ms`, one deadline miss in 20 s and
  no steady-state generated drops. The default GPU-input path then ran 776
  pairs with 767 GPU inputs, delivery p95 7.62 ms, `late p95 0.12 ms` and one
  miss in 775 pairs; an earlier 30 s run submitted 1257 frames with 1235 GPU
  inputs. Long soak, HDR, 4K and RTX 20/30 hardware were not available.
- **GPU-input transport is now default for 1080p/1440p.** The shared-texture
  path passed synthetic official 2x and 0.4.2 4x/6x probes (300 frames, no
  handle leak) and the real runs above. It is opt-out with
  `BRP_AI_GPU_INPUT=0`. The 2160p render target stays on CPU because synthetic
  4K 6x measured 20.6 ms GPU delivery versus 10.9 ms CPU. GPU input also
  bypasses the decoder's CPU content-dedup signature, so 30 fps content in a
  60 fps container is processed twice on that path; the CPU path retains dedup.
- **NR is not performance-parity with Veyra.** The external NeuralScreen child
  uses CPU RGBA transport and measured 27.7 ms worker delivery at 1080p in the
  synthetic NR probe. Veyra's published SF NR cost is 3.20 ms at 1080p on an
  RTX 5070 with a different, non-redistributable runtime. A GPU-resident NR
  runtime and shared-texture protocol are required; see
  `docs/51-veyra-parity-matrix.md`.
- **HDR output remains disabled.** The decoder now carries an explicit color
  contract and sends P010/PQ/HLG/BT.2020/unknown input to the safe swscale path
  instead of the 8-bit video processor, but HDR10/P010/FP16 presentation still
  needs a dedicated output path and real HDR display validation.
- **Runtime integrity is size-checked at startup.** Import writes a SHA-256
  manifest for every runtime file; startup verifies sizes, while import/repair
  computes hashes. A local writer can still rewrite the manifest, so it is an
  integrity/repair aid, not a trust signature.
- **Neural Rendering runtime is not bundled.** NeuralScreen 2.7.0 is downloaded
  from its official upstream release by the signed dependency manager. Its
  license is PolyForm Strict 1.0.0 and the NVIDIA NR runtime remains NVIDIA
  property, so Veyla does not redistribute either. A local runtime-import
  remains available for offline users. DLSS-G 2x still uses the signed NVIDIA
  driver runtime.
- **DLSS-G above 2x needs the optional 0.4.2 proxy.** The signed dependency
  manager downloads the official DLSSG-SM86 0.4.2 release, verifies it and
  installs the modern `version.dll` layout used on RTX 20/30/40. Veyla does not
  bundle it. Without the download, the multiplier stays at the driver-supported
  2x. RTX 20/30 execution was not available for this pass; RTX 4090 4x was
  verified with `requested=4 effective=4 generated=3`.
- **FSR SR worker is probe-validated, not AMD-end-to-end validated.** No AMD
  hardware was available. FSR-G remains in-process.
- **Optical Flow is blocked on driver 32.0.16.2124** by an NVIDIA runtime
  `Close()` failure; the global-motion fallback is used.
- **First enhanced frame** still pays roughly 0.5 s of NGX warm-up in the
  measured session; steady-state latency is at the Phase 2.7 reference.
- **The online installer downloads the full signed setup.** The bootstrap and
  manifest are component-aware, but the current transport is one verified
  setup artifact rather than per-component deltas. The app updater also
  downloads the full setup. Both verify the RSA manifest/signature and SHA-256
  before execution.
- **Offline settings remain in `%APPDATA%`.** The Offline Full ZIP is
  extract-and-use for binaries and runtimes; user settings and pairing live in
  `%APPDATA%\BetterRemotePlayNext` so a newer ZIP preserves them.
- **Authenticode signing remains pending.** No trusted code-signing certificate
  was available. The setup and payload executables are validly signed by the
  Veyla release RSA key but are `NotSigned` to Windows; SmartScreen may warn.
  See `docs/31-release-signing.md`.
- **AGPL source publication remains pending.** The local source archive and
  `.sha256` sidecar are prepared and verified, but public distribution must
  publish them (or a compliant written offer) with the binaries.
- **Active-stream update protection was validated in Beta21.** On a live PS5
  session the update card and download remained available, Install was rejected
  with "Disconnect before installing the update", no setup process started, and
  the stream continued. After disconnect, the isolated staging install accepted
  the update and restarted at beta21. It was not re-run for Beta22.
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

- DLSS-G 2x is the clean cadence and the fallback when no proxy is present.
- 3x-6x require the user-supplied 0.4.x proxy. On the RTX 4090, 4x from a
  ~30 fps PS5 source produced around 120 output fps with three generated
  frames per pair; 6x was validated in the synthetic probe with
  `MaxGeneratedFrames=5`. A 60 fps source at 6x is still limited by worker and
  display headroom, not by the selector.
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
- 1440p DLSS-G 4x was verified at around 120 output fps from a ~30 fps source;
  60 fps sources at 4x/6x and 1440p high-refresh soak testing remain open.
