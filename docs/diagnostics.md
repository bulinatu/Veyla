# Streaming diagnostics: what each number means

These metrics describe different stages. They are not interchangeable and must
not be added together as an exact end-to-end latency.

| Field | Stage | Meaning |
|---|---|---|
| `encwait` | RTP → decoder | Time between a completed compressed access unit entering the queue and the decoder taking it. Not packet age, not total latency. |
| `encq` | Encoded queue | Current compressed-unit depth. Hard cap is time-based (`EncodedQueueFrames`). |
| `encdrops` | Encoded queue | Compressed units discarded because the queue hit its cap. Veyla requests an IDR after this, throttled/backed off. |
| `idr` | Session | IDR requests actually sent in the interval. |
| `dqpeak` | Decoder → presentation | Peak decoded-frame queue depth. Hard cap is 8; measured after trimming. This is a burst buffer, not the presentation budget. |
| `stale` | Decoded queue | Unique frames discarded after more than two source intervals in the decoded queue (`2 * 1000 / measured unique FPS`). |
| `fresh` | Decoded queue | Unique frames discarded within two source intervals. These are the pacing-relevant trims. |
| `dup` | Decoder | Repeated/near-repeated frames intentionally discarded. Not visible drops. |
| `age` | Decoder → pull | Decoded-frame age when pulled for presentation (`decoded_ms` to now), with p50/p95/p99. |
| `cadence` | Presentation | Interval between actual Present calls, p50/p95/p99. |
| `present_lag` | Present → scanout | DXGI frame-statistics estimate, clamped to ≥0. It can be unavailable and is not total latency. |
| `refresh_holds` | Scanout | Cumulative refreshes that repeated the previous picture. Expected for 30 fps content on a 120/240 Hz display; not a frame drop. |
| `refresh_holds_per_s` | Scanout | Per-second refresh-hold rate; the canonical bridge field. |
| `present_lost` | DX12 only | `Present` returned false (surface unavailable/device lost). The D3D11 fallback does not expose a Present result, so it logs `n/a (D3D11)` and publishes `present_lost_valid=false`; zero is not proof there. |
| `retry_eligible` | Connect | A failed connect can be retried without changing the profile; the console may still be releasing the previous session. |
| `auto_retry` | Connect | True only for transient failures. A console `in_use` response is manual-retry only. |
| `failure` | Connect | Stable failure kind (`in_use`, `unreachable`, `start_failed`, `session_ended`). |
| `retry_hint` | Connect | User-facing explanation when `retry_eligible` is true. No fixed delay is assumed. |
| `shown_fps` | Presentation | Measured presented rate. |

## Approximate decomposition

For a single frame, the closest available decomposition is:

`encwait + decode + decoded age + present_lag`

Each term is measured at a different stage and may be averaged over different
windows. Do not present their sum as an exact end-to-end latency.

## NGX feature lifetime and GPU memory separation (Phase 2.4)

`gpu-mem-detail:` is logged next to the regular `gpu-mem:` samples:

| Field | Meaning |
|---|---|
| `ngx-features` | Live `CreateFeature` handles (SR + DLSS-G), process-wide. |
| `sr-live`, `fg-live` | Whether each feature is currently created. |
| `veyla-owned` | Bytes in textures Veyla created (`sr` + `fg`), not NGX internals. |
| `process-private` | Windows process private commit, for system-RAM separation. |

Feature create/release transitions are logged by `ngx_state.cpp` as
`[ngx] feature create|release <name> live=<count>`. A retained feature emits no
transition on reconnect; a hard stop emits one pair per session.

Diagnostic switches (not persisted, never a normal user mode):

| Variable | Default | Purpose |
|---|---|---|
| `VEYLA_NGX_REUSE=0` | enabled | Hard-stop SR/DLSS-G per session instead of retaining them. |
| `VEYLA_NGX_NO_FG=1` | off | Create DLSS SR but not DLSS-G, to isolate the two leaks. |
| `VEYLA_AI_OFF=1` | off | Skip SR, DLSS-G and NR to measure decoder/session memory alone. |
| `VEYLA_NO_UPDATE=1` | off | Do not contact the update endpoint; used by clean-install and package tests. |
| `BRP_FG_TRACE=1` | off | Per-presented-frame `fgtrace:` line with stable source id and stage times. |

`fgdeadline:` is the once-per-second aggregate: pair late/ready-late, decoded
frame age, stage p95 (NR/SR/FG), deadline-miss causes, generator gate wait and
queue depth. It distinguishes a source-age problem, NR/SR/FG processing,
submission, scheduler/scanout and a dropped pair. A late generated frame is
counted separately from a refresh hold.

## Asynchronous NR (Phase 2.4)

`BRP_NR_ASYNC=1` selects the bounded async NR pipeline. The worker thread owns
the blocking NR worker process; the presentation thread keeps one pending and
one completed frame, polls without blocking, and applies its own deadline
(`BRP_NR_DEADLINE_MS`, default 10 ms). A late result is discarded by source id
and can never enter a later frame or a later session. The default remains the
synchronous path because the measured frame age was lower; see the Phase 2.4
report for the hardware comparison.

## Disposable AI worker (Phase 2.5)

`veyla-ai-worker.exe` is launched once per Remote Play session during the
connect handshake and terminated before the next session. It owns NVIDIA NGX
(DLSS SR/DLAA, DLSS-G, Neural Rendering, Optical Flow), the D3D11/D3D12
devices and every enhancement texture/cache. The main process keeps only the
decoder, audio, controller, network and presentation.

Transport:

- Two shared-memory input slots (`ShmHeader` + `kInputSlots * slot_bytes`);
  the main process copies one RGBA frame per slot and never reads it back.
- Fixed-layout `Message` records over a message-mode named pipe.
- The worker duplicates its shared D3D12 output handles into the main process
  once at `Ready`; the main process keeps those handles for the session and
  closes them at `Stop`.
- One frame submission in flight, plus a bounded one-pair lookahead. Output
  sets carry the source `frame_id`; stale results are rejected.
- The main process consumes a pair only after its real frame is presented.

Structured diagnostics:

| Identifier | Meaning |
|---|---|
| `AI_WORKER_001` | worker launch/connect |
| `AI_WORKER_002` | worker init/ready (duration, geometry, FG/NR flags) |
| `AI_WORKER_003` | worker stopped (submitted/outputs, forced termination if needed) |
| `AI_WORKER_004` | worker processing/handle failure |
| `AI_WORKER_005` | main-process activation or start fallback |
| `AI_WORKER_006` | runtime fallback (worker exit, submit failure) |
| `AI_IPC_007` | IPC timeout |
| `AI_SESSION_008` | stale result / session rejection |
| `AI_WORKER_009` | worker log pruning |
| `AI_WORKER_010` | first enhanced frame and startup timing |
| `APP_LIFECYCLE_001` | launcher parent watchdog |
| `aiworker:` (1 Hz) | submitted/outputs/pending, submit-ms and submission-to-output delivery p95 |
| `gpu-mem-detail: ai-worker-*` | main-process NGX/veyla counts around worker lifecycle |

`veyla-ai-worker.log` (per session, under the settings directory) records
adapter, ready/pre-shutdown DXGI local/non-local usage and shutdown. The
worker is never reused across sessions and never calls
`NVSDK_NGX_D3D12_Shutdown1`.

FSR SR can run in the worker on the same D3D11/D3D12 device and shared-output
contract; FSR-G retains the in-process path because it needs the existing
motion estimator and single-output-set ownership. DLSS SR, DLAA, DLSS-G, NR
and OF use the worker when it starts successfully and fall back to the existing
in-process path on any worker failure.

NR worker initialization runs concurrently with SR/FG initialization. SR uses
the existing asynchronous output contract in the worker, so its GPU evaluation
overlaps the next stage instead of blocking on every frame.

Worker logs are pruned to the ten most recent per-session files. The first
enhanced output is logged once per session as `AI_WORKER_010`; worker launch,
readiness, startup duration and fallback remain in `AI_WORKER_00x`.

## Known limitations

- Packet arrival is not exposed by chiaki's video callback; the first tracked
  timestamp is compressed access-unit enqueue (`source_ms` is the best proxy).
- DXGI present-to-scanout can be unavailable or negative; negative values are
  clamped to zero for display.
- `refresh_holds` is not packet loss and not decoded-frame loss.
- Simulation scripts under `tools/` are policy models, not hardware results.
- Stable DXGI `CurrentUsage` does not include driver-private NGX residency;
  always sample the WDDM dedicated counter as well.
