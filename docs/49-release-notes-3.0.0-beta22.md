# Veyla 3.0.0-beta22 - release candidate

Status: **release candidate prepared locally; not tagged and not published.**
Beta20 and Beta21 artifacts, tags and releases are unchanged.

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
- NR -> DLSS SR synthetic chain with the user-supplied NeuralScreen runtime:
  NR initialized and processed; the saved 2560x1440 frame was visually valid.
- `ai_pipeline_tests`, `brp_next_tests` and `brp_next_streaming_tests` pass.
- The upstream 0.4.x root layout and the normalized `fg\` layout both import
  and run.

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
- Real PS5 validation covered 1080p -> 1440p, DLSS-G 4x, about 90 seconds.
  Long soak, HDR, 4K and 60 fps source at 4x/6x remain open.
- The proxy's default `MaxGeneratedFrames=3` limits 0.4.2 to 4x. Set it to `5`
  (or use the supplied configurator) before selecting 6x.
- AGPL corresponding-source publication remains mandatory with the binaries.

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
- `release-3.0.0-beta22.md`
- `Veyla-3.0.0-beta22-provenance.json` / `.md`

The RSA detached signature was verified with `update_verify_probe`. The
Authenticode check remains open pending a legitimate code-signing certificate.
