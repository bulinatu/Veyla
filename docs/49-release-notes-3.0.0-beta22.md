# Veyla 3.0.0-beta22 - release candidate

Status: **release candidate prepared locally; not tagged and not published.**
Beta20 and Beta21 artifacts, tags and releases are unchanged.
See `docs/51-veyra-parity-matrix.md` for the Veyra 2.2.3 capability and
performance comparison, including the remaining NR, HDR, 4K and VFG gaps.

## Highlights

- The AI Worker remains the sole owner of the optional DLSS-G proxy, NGX,
  DLSS Super Resolution, DLSS-G/MFG and Neural Rendering orchestration. The
  engine and the NeuralScreen child never load a second FG proxy.
- Added support for the modern 0.4.x proxy layout: `version.dll` is accepted
  alongside the legacy `winmm.dll`, and both Veyla's `fg\` layout and the
  upstream root layout (`version.dll` + `dlssg_sm86\`) are validated and
  normalized during import.
- The proxy's bundled `nvngx_dlssg.dll` is staged beside the application
  executables, because 0.4.x redirects the game-relative feature request. It
  remains user-supplied and is never bundled in the installer or source
  archive.
- RTX 40 is enabled only when the modern `version.dll` layout validates. The
  older winmm-only SM75/SM86 package remains excluded on Ada.
- Worker readiness is authoritative: the UI receives requested, effective,
  maximum and generated counts, and a mapped but unarmed proxy is reported as
  not ready rather than as active MFG.
- The shared-texture GPU input path is now the default for 1080p/1440p DLSS
  SR + DLSS-G. It removes the decoder readback and both RGBA copies. A
  30-second real PS5 run submitted 1257 frames with 1235 GPU inputs; the final
  3-slot run used 767 GPU inputs out of 776 pairs with no transport fallback.
  `BRP_AI_GPU_INPUT=0` forces the CPU transport. 4K stays on CPU because the
  synthetic 4K 6x probe measured a GPU-input regression.
- Added P95 readiness budgeting, need-by deadline extension, a 1 ms base lead,
  stale generated-frame rejection, worker-pair output-set release on
  drops/stale results, immediate hung-worker termination, and unpaced deadline
  presentation for Worker-owned DLSS-G.
- The DLSS-G multiplier can now change live through the existing feature (no
  worker restart). An explicit 2x-6x request is adapted down after two
  consecutive bad pacing windows and back up after 20 seconds of stability.
  The multiplier cap now allows 4x on 144 Hz and 6x on 240 Hz instead of
  collapsing to 2x when the output does not divide the refresh exactly.
- Fixed a real GPU-input lifetime bug: `DuplicateHandle` creates the handle in
  the worker process, so the engine must not close that numeric value in its
  own handle table. The old close could destroy the shared fence or an
  unrelated local handle and cause intermittent open/duplicate failures.
- The worker caches opened shared textures/fences by kernel identity; retired
  decoder rings are retained and GPU-input failures are frame-scoped and
  retried before a CPU fallback.
- Added per-frame PS5 loss/recovery provenance (`frames_lost`, `recovered`) and
  forces an SR/FG history reset after a transport discontinuity. Structured FEC
  failures are logged with the wire frame index.
- Added an explicit source color contract and a conservative SDR gate: P010,
  PQ/HLG, BT.2020 or incomplete color metadata no longer silently passes through
  the 8-bit video processor. HDR output itself remains disabled.
- Runtime import now writes `veyla-runtime-manifest.txt` with a SHA-256 and
  size for every runtime file; startup verifies sizes and reports modified
  runtimes instead of accepting them silently.
- Release packaging now fails on missing D3D12/FSR/MSVC dependencies, a
  mismatched `version.txt`, or forbidden transient/user-runtime files.
  Provenance verifies the detached signature version/setup hash and requires the
  source sidecar.
- DX12 video settings are functional on the active watch path. `render_target`
  resizes the DX12 swapchain and is applied live; sharpening runs as a CAS pass
  in the DX12 shader and is applied live; NVIDIA Reflex markers/boost are bound
  to the DX12 device. The duplicate `video.output` control was retired rather
  than left as a no-op.
- Beta22 ships a signed component/dependency manifest and seven hashed component
  ZIPs in addition to the full setup. The manifest records every file path,
  size, SHA-256, component version, architecture, compatibility, dependency,
  license and official upstream source URL. Installer repair is verified to
  restore only missing/corrupt files and to write zero files when everything is
  already valid.

## Distribution

- `Veyla-3.0.0-beta22-Online-Installer.zip` is a ~0.28 MB bootstrap. It fetches
  the signed `Veyla-Release-Manifest.json`, verifies its RSA signature, downloads
  the signed setup, verifies the setup SHA-256, and installs it.
- The bootstrap/launcher is a GUI-subsystem executable with a native Windows
  progress dialog. It never opens a console, CMD, PowerShell or terminal window,
  and it does not spawn a shell for downloads. The full GPUI setup owns the
  welcome, compatibility, installation and finish screens.
- `Veyla-3.0.0-beta22-Offline-Full.zip` is a ~156 MB extract-and-use package.
  `Veyla-Launcher.exe` verifies the signed payload manifest and starts Veyla
  without internet.
- Both packages contain the same 44 application files. The dependency audit
  reports every direct import as app-local or a Windows system DLL.
- `Veyla-Components-3.0.0-beta22.json` + `.sig` and seven component ZIPs are
  generated by `tools\make_component_manifest.ps1`. They describe and hash the
  complete dependency inventory; the current transport remains the full signed
  setup, with repair available from the embedded signed payload.
- See `docs/52-distribution.md`.

## Validation completed

- Synthetic D3D12 worker probe, RTX 4090, 1920x1080 -> 2560x1440:
  - 2x used the official NVIDIA runtime.
  - 3x/4x/5x/6x with 0.4.2 armed the proxy and returned 2/3/4/5 generated
    frames. Captured generated frames were present and distinct after warm-up.
  - 6x required `MaxGeneratedFrames=5` in `dlssg_sm86.ini`; the default `3`
    correctly reported a 4x maximum.
- Real PS5 stream, 1920x1080 -> 2560x1440, DLSS SR + DLSS-G 4x, 0.4.2 proxy,
  RTX 4090:
  - Worker: `requested=4 effective=4 max=6 generated=3 proxy_present=1
    proxy_mapped=1 proxy_ready=1 fallback=0`.
  - Engine: `mult=4 proxy=1`; about 120 output fps from a ~30 fps source.
  - The captured pairs contain three generated frames per real frame.
- Final default GPU transport, real PS5 stream, 1920x1080 -> 2560x1440, 4x,
  0.4.2 proxy, three decoder slots: 776 source pairs, 767 GPU inputs (99%),
  worker `requested=4 effective=4 max=6 generated=3`, delivery p95 7.62 ms,
  `late p95 0.12 ms`, `ready_late p95 0.00 ms`, one deadline miss in 775
  pairs, no transport fallback. An earlier 30 s run submitted 1257 frames with
  1235 GPU inputs (98%) and no worker restart.
- Final default CPU transport, real PS5 stream, 1920x1080 -> 2560x1440, 4x:
  `late p95 0.38 ms`, `ready_late p95 0.12 ms`, one deadline miss in 20 s,
  no steady-state generated drops, output around 120-136 fps.
- GPU input, synthetic: official 2x and 0.4.2 4x/6x returned the expected
  generated counts with `gpu_input=1`; 300 consecutive frames completed without
  handle leaks. 1080p->1440p 6x worker delivery was 8.48 ms p50 / 9.04 ms p95
  on GPU input versus 10.71 / 11.23 ms on CPU.
- Synthetic 4K: 1080p->4K 6x CPU worker delivery 10.79 / 11.24 ms; GPU input
  20.76 / 21.52 ms, so 4K stays on CPU. 4K->4K with a 1440p SR input works on
  CPU at 35.15 / 35.76 ms worker delivery.
- NR -> DLSS SR synthetic chain with the user-supplied NeuralScreen runtime:
  NR initialized and processed; the saved 2560x1440 frame was visually valid.
- `ai_pipeline_tests`, `brp_next_tests` and `brp_next_streaming_tests` pass.
- The upstream 0.4.x root layout and the normalized `fg\` layout both import
  and run. A modified installed runtime is detected by the manifest test.
- Isolated installer test: the final signed setup installed to an empty temp
  folder (`--mode=install --headless --yes --no-launch`), wrote 44 payload
  files and reported `3.0.0-beta22`. A separate isolated Beta21 installation
  updated with the final setup (`--mode=update`), wrote 7 changed files and
  reported `3.0.0-beta22`. The user's normal installation was not touched.
- Repair test: one font file was corrupted and one license file was deleted;
  `--mode=repair` restored exactly 2 files, all 44 manifest hashes matched, and
  an immediate second repair wrote 0 files.
- Failed-update rollback test: a locked `veyla.exe` forced the update to fail
  with access denied. Every Beta21 payload hash was restored, `version.txt`
  stayed `3.0.0-beta21`, and `update-failed.txt` reported `Rollback: ok`. A
  subsequent repair completed Beta22 with all 44 hashes valid.
- Online Installer test: the bootstrap fetched the signed release manifest,
  verified its RSA signature, downloaded the 164 MB setup over HTTP, verified
  its SHA-256, ran the signed setup headlessly and installed 44 files at
  `3.0.0-beta22`. A second run verified the installed manifest and reported the
  installation already complete without running the installer again.
- Resume test: a local server closed the first setup response after 1 MiB. The
  bootstrap kept the 1,048,576-byte partial file and failed cleanly; the second
  run requested `Range: bytes=1048576-`, received 206, matched the signed
  SHA-256 and installed 44 files at `3.0.0-beta22`.
- Bootstrap GUI test: the packaged binary reports PE subsystem 2 (Windows GUI),
  contains the Common Controls v6 manifest, opens the native `Veyla Setup`
  progress window for verification and closes cleanly without a console.
  Headless stdout/stderr redirection still works for automation.
- Offline Full ZIP test: extracted to a clean temp folder; `Veyla-Launcher.exe`
  verified all 44 payload files against the signed manifest without internet.
  `dist\Veyla` and the offline payload are byte-identical for all 44 files.
- Dependency audit: 46 PE files in `dist\Veyla`; every direct import is
  app-local or a Windows system DLL.
- Component manifest verification: 7 component archives and all 44 file
  entries matched their declared sizes and SHA-256 values.

## Known limitations

- No production Authenticode certificate is available. The setup and payload
  are validly signed by the Veyla release RSA key but are `NotSigned` to
  Windows; SmartScreen may warn.
- The NeuralScreen worker/runtime and the frame-generation proxy remain
  user-supplied. Their licenses do not permit redistribution without a written
  grant.
- RTX 20/30 proxy execution was not validated because no such GPU is present.
  The SM75/SM86 path is implemented and gated but must not be claimed as
  hardware-verified here.
- Real PS5 validation covered 1080p -> 1440p, DLSS-G 4x, about 90 seconds of
  accumulated runs. Long soak, HDR, 4K and 60 fps source at 4x/6x remain open.
- The proxy's default `MaxGeneratedFrames=3` limits 0.4.2 to 4x. Set it to `5`
  (or use the supplied configurator) before selecting 6x.
- GPU input is the default for 1080p/1440p but remains opt-out with
  `BRP_AI_GPU_INPUT=0`. It bypasses the decoder's CPU content-dedup signature,
  so a 30 fps game in a 60 fps container is processed twice on this path. The
  CPU path retains dedup.
- 4K stays on the CPU transport. Real 4K PS5/display validation is absent, and
  native 4K with a downscaled DLSS SR input cannot use the current GPU-input
  contract.
- NR remains an external NeuralScreen child on CPU RGBA transport. It is not
  performance-parity with Veyra's SF NR; see `docs/51-veyra-parity-matrix.md`.
- HDR transport/output is not enabled. The decoder now refuses unsafe 8-bit
  conversion of HDR/unknown input, but HDR10/P010/FP16 presentation still needs
  a dedicated output path and display validation.
- AGPL corresponding-source publication remains mandatory with the binaries.
- Online and in-app updates transport the full signed setup, not per-component
  deltas. The component manifest and ZIPs are the versioned inventory/repair
  layer. The bootstrap resumes interrupted setup downloads; the in-app updater
  currently restarts them.

## Upgrade and runtime import

Existing Beta21 installations can update through the signed setup. User
runtimes are preserved. To add or update a runtime:

```powershell
powershell -File install-ai-runtime.ps1 -Source <runtime-folder-or-zip> -AppDir <Veyla install folder>
```

The engine also accepts a `native` folder dropped into
`%APPDATA%\BetterRemotePlayNext\runtime-import`. Both the 0.4.x root layout and
the normalized `fg\` layout are accepted. The installer and source archive do
not contain the runtime.

## Local RC artifacts

Prepared in `dist/` but **not published**:

- `Veyla-3.0.0-beta22-setup.exe`
- `Veyla-3.0.0-beta22-setup.exe.sig`
- `Veyla-3.0.0-beta22-source.zip` and `.sha256`
- `Veyla-3.0.0-beta22-Offline-Full.zip`
- `Veyla-3.0.0-beta22-Online-Installer.zip`
- `Veyla-Release-Manifest.json` + `.sig`
- `Veyla-Components-3.0.0-beta22.json` + `.sig`
- `components\Veyla-3.0.0-beta22-component-*.zip` (7 files)
- `Veyla-3.0.0-beta22-SHA256SUMS.txt`
- `release-3.0.0-beta22.md`
- `Veyla-3.0.0-beta22-provenance.json` / `.md`

The RSA detached signature was verified with `update_verify_probe`. The
Authenticode check remains open pending a legitimate code-signing certificate.
