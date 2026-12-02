# Veyla 3.0.0 beta 21 — pre-release notes

Status: **pre-release**. Beta 20 remains the published baseline and its tag,
artifacts and checksums are unchanged.

## Scope

Beta 21 moves the complete AI runtime lifecycle into the disposable
`veyla-ai-worker.exe`:

- SM75/SM86 DLSS-G proxy mapping and backend readiness in the Worker;
- DLSS SR, DLSS-G/MFG and Neural Rendering orchestration in the Worker;
- authoritative requested/effective/maximum/generated status over IPC;
- safe official 2x fallback when the proxy is missing, incompatible or not
  armed;
- optional user-runtime discovery, validation, import and repair;
- UI status based on Worker state, never on DLL presence alone.

## Architecture

`veyla.exe` remains the UI/settings client. `veyla-engine.exe` owns transport,
decode, presentation and the Worker job object. `veyla-ai-worker.exe` owns NGX,
the proxy, DLSS SR, DLSS-G and the optional NeuralScreen child. The legacy
`CreateRemoteThread` presenter path is not used by the production AI pipeline.

The Worker maps the proxy before `NvDlssSr::LoadRuntime` and before NGX
initialization. It uses the renamed `fg\veyla_fg_proxy.dll` copy when the
system `winmm.dll` is already resident. The first `timeBeginPeriod` call is
made after the proxy map so its forwarded winmm path is armed. The proxy must
load `sm86_backend.dll`; a loader log is diagnostic only. A mapped-but-unarmed
proxy makes the Worker fail fast so the shell can relaunch it on official 2x.

`NvDlssnr::Options.inject_fg_proxy` is false in the Worker. The NeuralScreen
child never becomes a second proxy host. If it exits, the Worker drops NR and
continues SR/FG; NR is not a prerequisite for MFG.

## Hardware policy

| GPU | Proxy policy | MFG status |
|---|---|---|
| RTX 20 (SM75) | allowed if the user runtime validates | 2x official; 3x-6x depends on runtime acceptance |
| RTX 30 (SM86) | allowed if the user runtime validates | 2x official; 3x-6x depends on runtime acceptance |
| RTX 40 (SM89) | **excluded by default**; no SM89 backend in the recovered package | official 2x |
| RTX 50 (Blackwell) | proxy never loaded | native NVIDIA MFG retained |
| Other/unknown | proxy not loaded | official path or safe fallback |

RTX 40 can be enabled only for an explicitly supplied, validated SM89-capable
runtime with `VEYLA_AI_SM86_RTX40=1`; this is an advanced test switch, not a
claim of support.

## Validation performed

- Deterministic AI runtime/IPC tests: PE architecture checks, proxy export
  (`DlssgProxy_Role`), proxy INI ceiling, NR file/runtime validation, discovery,
  import rejection, and Ready field round-trips. **PASS**.
- Synthetic Worker probe, four frames, no Remote Play stream, official 2x:
  Worker ready; SR active; `generated=1`; `effective_multiplier=2`;
  `max_multiplier=2`; four shared pairs opened; clean shutdown. **PASS**.
- Synthetic Worker probe with Neural Rendering enabled: Worker ready with
  `nr=1`, four output pairs, clean shutdown. **PASS** for NR orchestration;
  not a visual-quality measurement.
- Proxy attempt on the available RTX 4090: the recovered backend refused
  `CreateFeature` with `0xBAD0000B`; the Worker correctly refused to initialize
  NGX with the half-armed proxy. The shell fallback path relaunches official
  2x. **This is a hardware/runtime incompatibility, not a 4x validation.**
- No real PS5 streaming session was run for Beta21. No 3x/4x/5x/6x generated
  output is claimed as validated on RTX 30 or RTX 20.
- `system_info_probe` on the reference RTX 4090 reports
  `proxy_valid=1`, `proxy_supported=0`, `dlss_fg_multi=0`, `nr_valid=1`.
- The signed setup was built with the recovered RSA-3072 release key. Its
  detached signature and setup hash passed `update_verify_probe`; the embedded
  manifest signature passed, all 44 payload files matched their hashes, and a
  fresh isolated install reported version `3.0.0-beta21`.
- The Beta20 and Beta21 release-key headers/installer public keys are
  byte-identical in Git, so the existing update trust chain is unchanged.

## Enabling the optional runtimes

1. Obtain the matching NeuralScreen/Neural Rendering package and/or the
   DLSSG-SM86 proxy from their source.
2. Extract the package. Drop its `native` folder into
   `%APPDATA%\BetterRemotePlayNext\runtime-import` (or run
   `scripts\install-ai-runtime.ps1 -Source <folder-or-zip>`).
3. Restart Veyla. The engine validates and merges files into
   `<install>\nr\native`; existing user files are preserved.
4. Open **Video > Frame generation** or **Video > Neural**. A runtime is shown
   as active only after the Worker reports the corresponding state.

The proxy and NeuralScreen runtime are not bundled. PolyForm Strict 1.0.0 and
the absence of a redistribution grant prevent including them in the installer,
source archive or release assets.

## Known limitations

- RTX 40 is excluded from the recovered SM75/SM86 proxy. The reference 4090
  backend rejected the feature.
- RTX 20/30 3x-6x is implemented and gated, but was not tested on physical
  hardware in this environment.
- Proxy readiness requires `sm86_backend.dll`; a log line alone is not accepted.
- Multiplier changes restart the Worker. A loaded proxy cannot be unloaded
  safely, so 2x <-> >2 changes use a new Worker process.
- Neural Rendering was exercised with a synthetic Worker, not a live game.
- Authenticode signing and public AGPL source publication remain release
  requirements.

## Rollback

Set `VEYLA_AI_SM86=0` to force the official 2x runtime without a rebuild. The
in-process path remains available if the Worker cannot start. Beta 20 artifacts,
tag and checksums are not modified.
