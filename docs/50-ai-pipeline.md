# 50 - AI Worker pipeline and optional runtimes

This document describes the production AI ownership model in 3.0.0-beta22.

## Process ownership

| Process | Owns | Must not own |
|---|---|---|
| `veyla.exe` | window, settings, navigation, user-visible status | NGX, DLSS feature objects, proxy |
| `veyla-engine.exe` | Remote Play transport, decode, present, Worker job object, UI bridge | DLSS SR/DLSS-G/NR in the Worker path |
| `veyla-ai-worker.exe` | NGX init, SM75/SM86 proxy, DLSS SR/DLAA, DLSS-G/MFG, NR orchestration | networking, audio, controller, UI |
| NeuralScreen child (`nvngx.dll --live`) | its own NR model and presenter protocol | the DLSS-G proxy |

The Worker creates the NeuralScreen child and owns its job object. The child
does not receive the MFG proxy.

## Worker startup order

1. Parse `--ngx-dir`, `--nr-dir`, `--dlssg-dir`, `--fg-proxy-dir`,
   `--sm86-proxy`, `--fg-multiplier`, pipe/shared-memory names.
2. Read `Init` from the engine.
3. Inspect and validate the user runtime without loading it.
4. If the shell requested a proxy and the requested multiplier is above 2:
   map `fg\version.dll` (0.4.x), `fg\winmm.dll` (0.3.x), or the renamed copy
   before NGX.
5. Call `timeBeginPeriod(1)` after the map.
6. Best-effort wait for `sm86_backend.dll`; a loader JSONL alone is not
   accepted. A 0.4.x backend arms when the DLSS-G feature is created, so this
   pre-wait may legitimately time out.
7. Create the NVIDIA device.
8. Start the NR child asynchronously with `inject_fg_proxy=false`.
9. `NvDlssSr::LoadRuntime` and DLSS SR init.
10. `NvDlssFg::Start` with the requested multiplier. Re-check
    `sm86_backend.dll` after the feature is created. A failed proxy path uses
    `official_only=true`, which forces effective/max 2x.
11. Report `Ready` and then process frames.

## Ready contract

The IPC protocol version is 2. The Worker reports:

`worker_ready`, `sr_active`, `dlaa_active`, `dlssg_active`, `mfg_active`,
`proxy_present`, `proxy_mapped`, `proxy_ready`, `proxy_error`,
`requested_multiplier`, `effective_multiplier`, `max_multiplier`,
`generated_frames`, `nr_runtime_present`, `nr_runtime_valid`,
`nr_initialized`, `nr_active`, `nr_child_pid`, `nr_processing`, `nr_error`,
`ai_pipeline_mode` and a detail string.

The UI uses these values. Engine-local `DlssgProxyLoaded()` and file presence
are never used as proof of Worker feature state.

## Multiplier semantics

The Worker uses **generated frames**, not total output frames:

| Requested | Generated | Frames returned per source |
|---:|---:|---:|
| 2x | 1 | 2 |
| 3x | 2 | 3 |
| 4x | 3 | 4 |
| 5x | 4 | 5 |
| 6x | 5 | 6 |

The actual value is `NvDlssFg::effective_multiplier()` and `Output.generated`.
The UI must display both requested and effective when they differ. A change
across 2x restarts the Worker; a loaded proxy is never unloaded in place.

## Hard gates

- RTX 50: proxy disabled; native driver MFG remains.
- RTX 40: the older winmm-only SM75/SM86 package is rejected (the reference
  4090 backend returned `0xBAD0000B`). A 0.4.x package that ships
  `version.dll` and the newer PTX route is allowed after the Worker reports
  `proxy_ready=1`; Beta22 validated 4x on a real PS5 stream and 3x-6x in the
  synthetic probe on an RTX 4090.
- RTX 20/30: proxy candidate only when the user runtime validates and the
  backend actually loads. 3x-6x still depends on runtime acceptance.
- Missing/invalid proxy: official 2x.
- Missing/invalid NR: NR bypassed; SR/FG continue.
- NR child exit: NR bypassed; Worker continues.
- HDR input: NR bypassed for the frame; SR/FG continue.

## User runtime layout

`<install>\nr\native\` contains:

- `nvngx.dll` (NeuralScreen worker executable)
- `nvngx_dlssnr.dll`
- optional `nvngx.dll_ns-forwarder.dll`, Spout DLLs and `libraries\`
- optional `fg\version.dll` (0.4.x) or `fg\winmm.dll` (0.3.x),
  `fg\dlssg_sm86.ini`, `fg\dlssg_sm86\backend\sm86_backend.dll`,
  `fg\dlssg_sm86\kernels\fg_kernels.dll`,
  `fg\dlssg_sm86\runtime\nvngx_dlssg.dll`

The upstream 0.4.x release layout is also accepted directly:
`version.dll`, `dlssg_sm86.ini` and `dlssg_sm86\` in the supplied root. Import
normalizes it into `nr\native\fg\` and stages the bundled
`nvngx_dlssg.dll` beside the application, because the 0.4.x proxy redirects
the game-relative feature request.

The engine also discovers a previous `third_party\neuralscreen\native` build
tree and `BRP_NR_DIR` for development. A user can drop the extracted `native`
folder into `%APPDATA%\BetterRemotePlayNext\runtime-import`; the engine
validates and merges it on startup. `install-ai-runtime.ps1` performs the same
copy from a folder or ZIP and preserves existing files.

## Validation evidence

- 0.4.2 proxy, RTX 4090, synthetic D3D12 probe: 2x used the official path;
  3x/4x/5x/6x mapped the proxy and returned 2/3/4/5 generated frames with
  distinct captured output. `max` followed the INI (`3` → 4x, `5` → 6x).
- 0.4.2 proxy, real PS5 stream at 1920x1080 → 2560x1440, 4x:
  `requested=4 effective=4 max=6 generated=3 proxy_ready=1`,
  `[next] ... mult=4 proxy=1`, output around 120 fps from a ~30 fps source.
  Captured pairs contained three generated frames per real frame.
- The 0.4.2 upstream root layout imports and runs without manual renaming.
- RTX 20/30 SM75/SM86 proxy execution remains hardware-blocked; no such GPU
  is present in this environment.

## Licensing

The NeuralScreen worker/runtime and the SM86 proxy are not redistributed.
PolyForm Strict 1.0.0 and the absence of a written redistribution grant forbid
including them in the installer, source archive or release assets. The
installer and source package contain only the validation/import workflow.
