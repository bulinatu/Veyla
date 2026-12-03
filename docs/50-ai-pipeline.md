# 50 - AI Worker pipeline and optional runtimes

This document describes the production AI ownership model in 3.0.0-beta22.

## Process ownership

| Process | Owns | Must not own |
|---|---|---|
| `veyla.exe` | window, settings, navigation, user-visible status | NGX, DLSS feature objects, proxy |
| `veyla-engine.exe` | Remote Play transport, decode, present, Worker job object, UI bridge | DLSS SR/DLSS-G/NR in the Worker path |
| `veyla-ai-worker.exe` | NGX init, optional DLSS-G proxy, DLSS SR/DLAA, DLSS-G/MFG, NR orchestration, shared-input bridge | networking, audio, controller, UI |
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

The wire layout version is 3. Revision 4 is a capability-negotiated extension
carried in `Message::reserved`, so older v3 engines and workers remain
compatible and simply ignore the extension. The Worker reports:

`worker_ready`, `sr_active`, `dlaa_active`, `dlssg_active`, `mfg_active`,
`proxy_present`, `proxy_mapped`, `proxy_ready`, `proxy_error`,
`requested_multiplier`, `effective_multiplier`, `max_multiplier`,
`generated_frames`, `nr_runtime_present`, `nr_runtime_valid`,
`nr_initialized`, `nr_active`, `nr_child_pid`, `nr_processing`, `nr_error`,
`gpu_input` and a detail string.

The UI uses these values. Engine-local `DlssgProxyLoaded()` and file presence
are never used as proof of Worker feature state.

## IPC correlation and live worker status

- The engine assigns a process-global `pair_id` per submitted source frame.
  The Worker echoes it with a monotonic worker `output_seq`, the original
  `(session_id, source_id)`, and a zero-based per-pair output ordinal
  `generated_index`. `generated_index` is **not** the generated-frame count:
  the count remains the separate `generated` field. A generated output's
  identity is `(pair_id, generated_index, slot)` where slot 0 is the real
  frame and slots 1..generated are the generated handles in Pair order.
- QPC timestamps are carried for engine submit, worker receive, worker result,
  and engine receive. They are correlation/diagnostic data only; no timestamp
  is ever used as an identifier and GPU fence values are never treated as time.
- `transport_seq` remains explicitly unavailable.
- `Status` messages carry worker-authoritative requested/effective/max/active
  multiplier, fallback flags, readiness, pipeline mode, capability bits, a
  status sequence and a QPC timestamp. The engine updates its status only from
  Ready/Status/Pair; `SetFgMultiplier` updates only the request and never the
  effective value.
- Pair output sets are range/kind validated before indexing the local handle
  table. Malformed Pairs fail the worker instead of reading out of bounds.
- Compatibility: a v4 engine talking to a v3 Worker sees revision 0 and uses
  the legacy Ready fields; a v3 engine talking to a v4 Worker ignores the new
  `Status` type and the revision-4 overlays. A newer-than-known revision falls
  back to the legacy fields rather than guessing a layout on either side.
- The v3 wire ABI is frozen at 600 bytes. Compile-time `sizeof`/`offsetof`
  assertions and byte-level encode/decode fixtures protect the legacy layout;
  revision 4 only overlays free fields and never changes the v3 size.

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
- HDR input: NR bypassed for the frame; SR/FG continue. The live PS5 path
  still requests SDR HEVC; the decoder now rejects P010/PQ/BT.2020/unknown
  input from the 8-bit video processor and reports an explicit color contract.
- GPU input: the shared-texture path is the default for the 1080p/1440p DLSS
  SR + DLSS-G worker pipeline. `ai.sr_model=auto` resolves to DLSS on NVIDIA
  and is eligible exactly like explicit DLSS; a non-NVIDIA adapter, FSR, NR,
  a downscaled SR input or a 4K target keeps the CPU transport.
  `BRP_AI_GPU_INPUT=0` forces the CPU shared-memory transport. The worker
  caches opened textures/fences by kernel
  identity, and a failed input is frame-scoped: the engine drops one frame,
  releases the input lease, and retries. Three failures in five seconds fall
  back to CPU for the session. The 2160p render target deliberately stays on
  the CPU transport because the synthetic 4K 6x probe measured a GPU-input
  regression (20.6 ms vs 10.9 ms worker delivery).
- Source-frame dedup: the decoder builds a 64x64 grey signature from the
  centre 80% of every frame. The CPU path samples the RGBA buffer directly.
  The GPU-input path samples the NV12 Y plane in a compute shader before the
  video-processor colour conversion, so the readback waits for the already
  queued decode and compute rather than the full-frame RGB blit; only 4 KB is
  copied back, never the frame. If the Y-plane SRV is unavailable, it falls
  back to sampling the RGBA output texture. The classifier keeps a frame when
  it is the first frame after a content change, when the arrival cadence is
  not roughly half the previous content interval, or when it is a third or
  later repeat. That preserves static 60 fps scenes, rapid changes, frame IDs,
  timestamps and FG cadence; the first repeat after a change is deliberately
  kept because there is no cadence history yet. The PS5 transport carries no
  usable PTS/DTS/repeat_pict identity (all are absent or zero), so sampled
  content is the only available signal. `BRP_GPU_DEDUP=0` disables the GPU
  sampler for A/B measurement; `BRP_DECODE_PROBE=1` reports its per-frame
  cost. The compute shader preserves the caller's CS bindings because the
  decoder shares the immediate context with the SR path. A CPU/GPU/luma source
  switch resets the classifier so two different signatures are never compared.
  The luma path uses a stricter repeat threshold (SAD < 50 and fewer than 8
  changed samples) for cadence/duplicate decisions while keeping the broad
  threshold for `near_duplicate`: encoding noise keeps true repeats close, but
  low-contrast new content can also stay under the broad threshold and would
  otherwise prevent the classifier from ever establishing a content interval.
- Source-frame identity and telemetry (Step 04-B): every decoded frame carries
  `(session_id, source_id)`. `session_id` advances on every `Start()`;
  `source_id` stays monotonic across reconnects, so the pair is unique without
  resetting a counter that a late frame might still reference. `transport_seq`
  is explicitly unavailable (`0xFFFFFFFF`) because the chiaki video callback
  does not expose the wire frame index. Sample provenance is CPU RGBA, GPU NV12
  luma, GPU RGBA fallback, or unavailable. Duplicate class is unique,
  near-duplicate, or exact duplicate. Zero-SAD and changed-sample evidence are
  recorded when the classifier's comparison pass produced them; otherwise they
  are `-1` and carry an explicit unavailable flag. QPC decode/sample timestamps
  are telemetry only and never feed pacing or dedup decisions. Bounded
  per-thread rings (256 records each) are opt-in via `BRP_FRAME_TRACE=1`;
  verbose one-line diagnostics additionally require
  `BRP_FRAME_TRACE_VERBOSE=1`. Aggregate disposition counters are always on and
  allocate nothing.
- Near-duplicate uniqueness is per layer, not global: `duplicate` is the
  classifier's exact-repeat decision, `near_duplicate` is the broader visual
  similarity signal, and the queue-trim layer may drop a near-duplicate before
  a unique frame while still counting it as a duplicate trim, not a unique
  drop. A frame can therefore be unique at the source/accounting layer and
  near-duplicate at the trim layer; do not expect one global duplicate flag to
  agree with every counter.
- Telemetry corrections: the three rings are drained through a bounded
  caller-buffer API (`DrainTelemetry`), with per-ring size and overflow counts
  (`TelemetryStats`). This is caller-drained only: no production consumer,
  trace export, or UI integration is installed. The diagnostics owner supplies
  the buffer, must be the sole logical consumer, and should poll often enough
  to avoid the 256-record ring overflow. Concurrent drains are serialized;
  one owner is still recommended. Ring reset is lifecycle-only and waits for in-flight
  producers/consumers; session start no longer clears the rings, so records
  keep their `session_id` and remain drainable across reconnects. Decode
  timestamps are split into receive completion (`qpc_receive_end`), conversion
  completion (`qpc_decode_end`), and queue insertion (`qpc_enqueued`);
  `queue_wait_us` is measured only from queue insertion. A FeedFailure IDR
  rejected by backoff stays pending with its original reason and is sent once
  through the common counted path. Verbose tracing is copied to a deferred
  one-record slot while `frame_mutex_` is held; `FlushVerboseTelemetry` prints
  it outside the lock with the existing one-line-per-second limit.
- Tests: `frame_content_tests` covers 30-in-60 repeats, static scenes, rapid
  changes, identical-looking distinct frames, HUD-only repeats, timestamp
  anomalies, reset/multiplier changes, classifier evidence, GPU/CPU RGBA and
  luma sample equality, classifier equality, sampler reuse and fail-safe null
  inputs. `frame_telemetry_tests` covers ring capacity/overflow, bounded
  draining, no-allocation push/pop, SPSC stress, reset races, QPC semantics,
  unavailable sentinels, provenance mapping and disposition snapshots.
  `brp_next_streaming_tests` covers session epochs, source dispositions,
  fresh/stale drops, queue-pressure sequencing, live versus take depth,
  teardown accounting, drain across restarts, queue residence timestamps,
  FeedFailure IDR pending/backoff, deferred verbose tracing and `NoteLoss()`
  locking. GPU cases skip cleanly when no D3D11 device is available.
- Measured on the RTX 4090 at 1920x1080/144 Hz: the synthetic 1080p luma
  sample costs 0.03 ms/frame. A real PS5 30-in-60 session with GPU input and
  DLSS-G 4x measured a 33.1 ms source cadence, about 32.7 unique frames/s,
  32.6 source submissions/s to the worker, and 128 fps output. The sampler
  averaged 0.68 ms/frame (0.89 ms max), the whole video-processor stage
  0.92 ms (2.06 ms max), `decode_ms` 1.15 ms, frame age 11.4 ms, present lag
  0, zero deadline misses and zero worker fallbacks. The synthetic figure
  excludes the decoder's GPU completion; the real figure includes it, which is
  why it is higher. The A/B baseline with `BRP_GPU_DEDUP=0` saw 60 unique
  frames/s, 60 source submissions/s, `vp` 0.18 ms and 121 fps output (2x
  effective). Dedup therefore halves the source/SR workload while the sampler
  adds about 0.7 ms per decoded frame; the decode budget is 16.7 ms and the
  end-to-end age/present remained healthy. The FG generated-frame count is
  similar because the multiplier rises from 2x to 4x. The worker status
  `fg_effective_multiplier` field stayed at its startup 2x value even though
  `qmax=4` and the 128 fps output confirm the live 4x path; this is a
  telemetry inconsistency, not an ownership/fallback failure.
- Full-pipeline synthetic check: a 480-frame 1080p60 H.264 clip whose content
  is 30 fps duplicated to 60 fps, decoded in real time through the GPU path,
  reported 0 duplicates with `BRP_GPU_DEDUP=0` and 203-204 duplicates / 240
  near-duplicates with dedup on, still at 60 fps. A 60 fps control clip
  reported 0 duplicates with dedup on. The `decode_probe --gpu-only --release
  --realtime` path exercises the same decoder, luma sampler and classifier as
  the live session.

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
the game-relative feature request. Discovery validates every candidate and
prefers a fully valid modern `version.dll` tree over a legacy `winmm.dll`
tree; a legacy tree is selected only when no modern tree is valid. RTX 40
still requires the modern layout for MFG.

The engine also discovers a previous `third_party\neuralscreen\native` build
tree and `BRP_NR_DIR` for development. A user can drop the extracted `native`
folder into `%APPDATA%\BetterRemotePlayNext\runtime-import`; the engine
validates and merges it on startup. `install-ai-runtime.ps1` performs the same
copy from a folder or ZIP and preserves existing files. Import writes
`veyla-runtime-manifest.txt` with a SHA-256 and size for every runtime file
(INI/log/marker files excluded). Startup checks sizes; import/repair computes
the hashes. A modified runtime is reported as an integrity failure instead of
silently accepted.

## Pacing and recovery

- The engine keeps at most one Worker request and one queued pair in flight.
  The Worker's 3-set output ring is released on the real frame, on a stale
  duplicate, and on every terminal draw drop, so a bad presentation cannot
  starve the next pair.
- A deadline timeout terminates the hung Worker immediately (bounded ~500 ms)
  instead of waiting through the 3 s + 2 s graceful/force stop path.
- Worker readiness uses a P95 delivery budget (plus one output step) after the
  first eight warm-up outputs; the deadline is extended to the queued pair's
  need-by time instead of timing out during normal overlap.
- Generated frames are scheduled on absolute deadlines with a 1 ms base lead;
  the first generated frame is never placed in the past. Frames more than
  `max(5 ms, 1.5 * step)` late are skipped rather than presented as a catch-up
  burst; the real frame keeps its slot.
- The adaptive scheduler can lower an explicit 2x-6x request after two
  consecutive bad two-second windows and raise it again after 20 s of stable
  pacing. A manual multiplier-only change uses the same live path. Both are
  applied to the existing DLSS-G feature through the next Frame message and do
  not restart the worker. Other worker-owned AI settings still reinitialize it.
- Console `frames_lost`/`recovered` are carried into `DecodedFrame` and force
  an SR/FG history reset for that source frame. The structured
  `CHIAKI_EVENT_VIDEO_FEC_FAILURE` event is logged with its wire frame index.
- Worker DLSS-G output uses the same unpaced deadline presentation as the
  in-process generators.

## Validation evidence

- 0.4.2 proxy, RTX 4090, synthetic D3D12 probe: 2x used the official path;
  3x/4x/5x/6x mapped the proxy and returned 2/3/4/5 generated frames with
  distinct captured output. `max` followed the INI (`3` → 4x, `5` → 6x).
- 0.4.2 proxy, real PS5 stream at 1920x1080 → 2560x1440, 4x:
  `requested=4 effective=4 max=6 generated=3 proxy_ready=1`,
  `[next] ... mult=4 proxy=1`, output around 120 fps from a ~30 fps source.
  Captured pairs contained three generated frames per real frame.
- The 0.4.2 upstream root layout imports and runs without manual renaming.
- GPU input (`--gpu`), RTX 4090 synthetic: official 2x and 0.4.2 4x/6x
  returned the expected generated counts with `gpu_input=1`; 300 consecutive
  frames completed without a handle leak. 1080p->1440p 6x worker delivery was
  8.51 ms p50 / 9.26 ms p95 versus 10.78 / 11.25 ms on the CPU transport.
- Final default GPU transport, real PS5 1920x1080 → 2560x1440, 4x, 0.4.2
  proxy, three decoder slots: 776 source pairs, 767 GPU inputs (99%), worker
  `requested=4 effective=4 max=6 generated=3`, delivery p95 7.62 ms,
  presentation `late p95 0.12 ms`, `ready_late p95 0.00 ms`, one deadline miss
  in 775 pairs, no transport fallback. An earlier 30 s run submitted 1257
  frames with 1235 GPU inputs (98%) and no worker restart. The real fix was
  that `DuplicateHandle` creates the handle in the worker process; the engine
  must not close that numeric value in its own handle table.
- Final default CPU transport, real PS5 1920x1080 → 2560x1440, 4x: Worker
  `requested=4 effective=4 max=6 generated=3`, `late p95 0.38 ms`,
  `ready_late p95 0.12 ms`, one deadline miss in 20 s, zero generated drops in
  the steady window, output around 120-136 fps.
- Synthetic 4K: 1080p->4K 6x CPU worker delivery 10.91 / 11.49 ms; GPU input
  20.64 / 21.16 ms, so 4K stays on CPU. 4K->4K with a 1440p SR input works on
  CPU at 35.15 / 35.76 ms worker delivery; the GPU-input contract cannot carry
  a downscaled SR input.
- RTX 20/30 SM75/SM86 proxy execution remains hardware-blocked; no such GPU
  is present in this environment.

## Licensing

The NeuralScreen worker/runtime and the SM86 proxy are not redistributed.
PolyForm Strict 1.0.0 and the absence of a written redistribution grant forbid
including them in the installer, source archive or release assets. The
installer and source package contain only the validation/import workflow.
