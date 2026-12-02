# 50 - AI Worker pipeline and optional runtimes

This document describes the production AI ownership model in 3.0.0-beta21.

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
   map `fg\winmm.dll` (or the renamed copy) before NGX.
5. Call `timeBeginPeriod(1)` after the map.
6. Wait for `sm86_backend.dll`; a loader JSONL alone is not accepted.
7. If the proxy mapped but did not arm, fail the Worker before NGX init. The
   engine retries one fresh Worker without the proxy at official 2x.
8. Create the NVIDIA device.
9. Start the NR child asynchronously with `inject_fg_proxy=false`.
10. `NvDlssSr::LoadRuntime` and DLSS SR init.
11. `NvDlssFg::Start` with the requested multiplier. A failed proxy path uses
    `official_only=true`, which forces effective/max 2x.
12. Report `Ready` and then process frames.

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
- RTX 40: proxy disabled because the recovered package has SM75/SM86 kernels,
  not Ada/SM89. The reference 4090 backend returned `0xBAD0000B`.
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
- optional `fg\winmm.dll`, `fg\dlssg_sm86.ini`, `fg\dlssg_sm86\backend\sm86_backend.dll`,
  `fg\dlssg_sm86\kernels\fg_kernels.dll`,
  `fg\dlssg_sm86\runtime\nvngx_dlssg.dll`

The engine also discovers a previous `third_party\neuralscreen\native` build
tree and `BRP_NR_DIR` for development. A user can drop the extracted `native`
folder into `%APPDATA%\BetterRemotePlayNext\runtime-import`; the engine
validates and merges it on startup. `install-ai-runtime.ps1` performs the same
copy from a folder or ZIP and preserves existing files.

## Licensing

The NeuralScreen worker/runtime and the SM86 proxy are not redistributed.
PolyForm Strict 1.0.0 and the absence of a written redistribution grant forbid
including them in the installer, source archive or release assets. The
installer and source package contain only the validation/import workflow.
