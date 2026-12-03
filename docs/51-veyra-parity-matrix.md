# 51 - Veyra 2.2.3 performance-parity matrix

Status: Beta22 engineering reference. Veyra is a **read-only performance
reference**. No Veyra source, binaries, models, kernels or proxy files are
imported into Veyla.

This matrix separates four kinds of evidence:

1. **Veyra published** - numbers or capabilities stated in Veyra's own README,
   release notes or technical reports. They were not reproduced here.
2. **Veyla synthetic** - the Veyla worker probe on this RTX 4090 / Ryzen 9
   9950X3D machine, with the user-supplied 0.4.2 proxy and the user-supplied
   NGX/NR runtimes. Synthetic frames, not a real game.
3. **Veyla real** - a live PS5 Remote Play stream on the same machine.
4. **Unverified** - no hardware, runtime or test conditions available.

Veyra's own numbers mostly use an RTX 5070. They are not directly comparable
with Veyla's RTX 4090 numbers. A faster GPU can hide a less efficient pipeline;
the table therefore reports the measured stage cost and the conditions, not a
single "faster/slower" verdict.

## Capability matrix

| Capability | Veyra 2.2.3 reference | Veyla Beta22 current | Evidence | Remaining gap / bottleneck |
|---|---|---|---|---|
| NR model family | SF 310.9.16 A/B, up to 4 independent layers, 1080p internal budget; 1:1 AI Deblur at source resolution with 4 quality tiers | External NeuralScreen child, user-supplied runtime; one or more passes through the worker; CPU RGBA transport; no 1:1 deblur model | Veyla synthetic NR 1080p: worker delivery p50 27.7 ms / p95 28.3 ms, SR 0.84 ms, FG 3.16 ms. Veyra published SF NR 3.20 ms at 1080p / 11.79 ms at 4K on RTX 5070 (different model and GPU) | NR is the largest gap. The child protocol is CPU RGBA; a GPU-resident NR runtime and shared-texture/fence protocol are required. Veyla cannot lawfully import Veyra's NR DLLs or models. |
| DLSS Super Resolution / DLAA | Native D3D12 NGX; HDR 10-bit PQ; VSR strength, NIS sharpness, Smart SR; source-resolution 1:1 deblur | DLSS SR/DLAA through NGX in the worker; SDR 8-bit path; shared-texture input; no 1:1 deblur | Synthetic 1080p->1440p: SR 0.25-0.47 ms GPU input, 0.69 ms CPU. 4K output: SR 0.35-0.46 ms GPU input, 0.67-0.69 ms CPU. | SDR SR is competitive. HDR/10-bit SR is disabled; 1:1 deblur is not implemented. |
| DLSS-G / MFG multiplier | 2x-6x, high-quality 3x with mixed High/Medium generated frames; adaptive multiplier and fallback | 2x-6x through the 0.4.2 proxy; official 2x fallback; live multiplier change without worker restart; adaptive down/up under deadline misses | Synthetic 4x/6x: 3/5 generated frames at 1440p; real PS5 4x: 3 generated frames, 776 pairs with 767 GPU inputs, no transport fallback. | Veyla has no mixed-quality generated-frame budget; its proxy runtime is user-supplied and not redistributable. |
| VFG / alternative interpolation | NVIDIA VFG with internal 540p-1080p flow; AMD VFG 2x-8x; RIFE/DirectML/ANR options | No VFG/CUDA path; DLSS-G proxy only; FSR-G 2x in-process on AMD | Unverified for Veyla. Veyra's VFG claims are vendor/runtime-specific. | Requires a redistributable VFG/interpolation runtime and a CUDA/D3D12 interop path. Veyla cannot ship Veyra's vendor runtimes. |
| AMD FSR / FSR-G | FSR SR and FSR-G; AMD VFG 2x-8x on the AMD package | FSR SR in the worker; FSR-G 2x in-process | FSR paths are present but not re-benchmarked in this pass. | 8x AMD VFG and AMD NR are not implemented; hardware validation is absent. |
| Optical flow | NVOF / AMD FidelityFX OF / OpenCV DIS; 4/2/1 grids; overlap flow waits | DLSS-G's internal OFA is used; global-motion fallback; no standalone NVOF stage | Synthetic `motion 0.0 ms` for the DLSS-G path; no standalone OF benchmark. | Standalone optical flow is not a Veyla stage. DLSS-G quality depends on the proxy runtime. |
| 1080p processing | Supported | Supported | Synthetic and real PS5 1080p input; 1440p output. | None for SDR. |
| 1440p processing | Supported | Supported | Synthetic 1440p output, real PS5 1440p output. | None for SDR. |
| 4K processing | VFG 4K 3x user-verified on RTX 5070 with reduced internal flow; RTX Video SR 10-bit | 1080p->4K SR+FG synthetic 4x/6x works; 4K->4K SR with 1440p input works; GPU input is disabled for 4K because it is slower than CPU transport | Synthetic 1080p->4K 6x CPU: worker delivery p50 10.9 / p95 11.5 ms, FG 7.9 ms. 4K->4K 4x CPU: delivery p50 35.2 / p95 35.8 ms. 4K GPU input 6x: 20.6 ms, a regression. | Real 4K PS5/display validation is absent. Native 4K with SR downscale cannot use the current GPU-input contract. |
| HDR / SDR correctness | HDR10/PQ, 10-bit SR, HDR NR, HDR/SDR transitions | SDR only. Explicit color contract; P010/PQ/HLG/BT.2020/unknown input is refused by the 8-bit video processor and takes swscale; HDR output disabled | Color-contract logs and SDR gate tests. No HDR display validation. | A dedicated 10-bit/PQ presentation path, HDR metadata, and real HDR display validation are required. |
| GPU utilization / VRAM | Vendor runtimes; Veyra reports effect costs and load | Worker VRAM budget 23.4 GB; 4x 1440p worker ready ~1.14 GB local + ~0.10 GB non-local; 3-slot decoder ring adds ~25 MB at 1080p | Worker `ready local_mb=1144.3 non_local_mb=102.9 budget_mb=23370.0`. | No continuous GPU utilization telemetry in the comparison; VRAM is reported, utilization is not. |
| Processing latency | Veyra reports DLSS deadline lateness 0.954 -> 0.095 ms and VFG 0.304 -> 0.001 ms | Worker delivery p95 6.9-7.9 ms at 4x/1440p; presentation late p95 0.12 ms after the 1 ms base lead; 1 deadline miss in 775 pairs | Real PS5 run 2026-12-02. | Worker delivery includes SR+FG and a 5 ms probe poll; it is not directly comparable with Veyra's per-stage deadline lateness. |
| Frame pacing | P95 base+FG budgets, learned readiness, 0-1 ms margin, adaptive multiplier, rejection hold, dedup, exact wakes | P95 readiness budget, need-by extension, 1 ms base lead, stale generated-frame rejection, worker output-set release, live adaptive multiplier, immediate hung-worker kill | Real PS5: late p50/p95/p99 0.12 ms, one miss in 775 pairs; 3-slot GPU input 99% coverage. | No learned readiness phase or per-content rejection hold. Content dedup is disabled on the GPU-input path. |
| Sustained throughput | Veyra reports 120 fps from ~30 fps source at 4x in its own captures | Real PS5 4x: ~120 fps output from ~30 fps source; 776-1257 source pairs in 13-30 s; no transport fallback | Real PS5 logs. | Longer soak and 60 fps-source 6x real validation are still absent. |
| Worker startup / recovery | In-graph architecture; process isolation for AMD NR | Disposable worker, job object, immediate `Kill()`, GPU-input errors are frame-scoped and retried, 3-failure fallback; worker startup ~6.0 s | Real PS5 logs; `AI_WORKER_011` retry recovered without restart. | 6 s startup is high; no background/prewarmed worker swap. |
| Runtime integrity | Per-file manifest, signed portable update, atomic activation | Per-file SHA-256/size manifest, RSA updater, package preflight | `ai_pipeline_tests` manifest/tamper tests; setup signature verified. | Authenticode is still `NotSigned`; no code-signing certificate exists. |

## Synthetic worker measurements

All synthetic runs use the user-supplied 0.4.2 proxy with
`MaxGeneratedFrames=5`, DLSS SR + DLSS-G, RTX 4090, 120-300 frames. `delivery`
is the probe's submit-to-output time including the 5 ms poll sleep; `SR` and
`FG` are worker-reported stage times. They are **not** display latency.

| Workload | Transport | Submit p50/p95 | Delivery p50/p95 | SR p50/p95 | FG p50/p95 |
|---|---|---|---|---|---|
| 1080p -> 1440p, 4x | CPU | 0.361 / 0.519 ms | 11.386 / 12.009 ms | 0.78 / 1.09 ms | 4.48 / 5.93 ms |
| 1080p -> 1440p, 4x | GPU | 0.012 / 0.018 ms | 10.117 / 10.672 ms | 0.20 / 0.31 ms | 3.80 / 4.60 ms |
| 1080p -> 1440p, 6x | CPU | 0.362 / 0.484 ms | 10.713 / 11.227 ms | 0.76 / 1.00 ms | 5.62 / 6.97 ms |
| 1080p -> 1440p, 6x | GPU | 0.015 / 0.020 ms | 8.484 / 9.036 ms | 0.26 / 0.41 ms | 5.55 / 6.61 ms |
| 1080p -> 4K, 4x | CPU | 0.365 / 0.557 ms | 11.427 / 11.735 ms | 0.69 / 0.92 ms | 6.29 / 7.01 ms |
| 1080p -> 4K, 4x | GPU | 0.015 / 0.022 ms | 7.980 / 11.949 ms | 0.42 / 0.67 ms | 6.03 / 6.93 ms |
| 1080p -> 4K, 6x | CPU | 0.395 / 0.499 ms | 10.786 / 11.243 ms | 0.77 / 1.10 ms | 7.93 / 8.89 ms |
| 1080p -> 4K, 6x | GPU | 0.015 / 0.019 ms | 20.755 / 21.523 ms | 0.34 / 0.52 ms | 8.16 / 9.17 ms |
| 4K -> 4K, 4x (SR input 1440p) | CPU | 1.600 / 1.918 ms | 35.152 / 35.757 ms | 1.18 / 1.68 ms | 6.71 / 7.54 ms |

The 4K GPU-input regression is why `AiWorkerGpuInputWanted()` returns false for
a 2160p render target. The 4K->4K case also cannot use GPU input because DLSS
SR consumes a downscaled 1440p input, while the decoder ring is 4K.

## Real PS5 measurements

Machine: RTX 4090, Ryzen 9 9950X3D, 64 GB, 2560x1440@240 Hz. Stream:
1920x1080@60 container, 50 Mbps, 4x DLSS-G, 1440p output, 0.4.2 proxy.

| Run | Transport | Source pairs | GPU inputs | Worker delivery p95 | Presentation late p95 | Misses |
|---|---|---|---|---|---|---|
| Final CPU RC | CPU | 240 in 20 s | 0 | 8.12 ms | 0.38 ms | 1 |
| GPU, 2 decoder slots | GPU | 1257 in 21 s | 1235 (98%) | 6.88 ms | 3.62 ms (before lead) | 2 |
| GPU, 3 decoder slots | GPU | 776 in 13 s | 767 (99%) | 7.62 ms | 0.12 ms (after 1 ms lead) | 1 |

The 1 ms base lead change (`FgOutputBase`) removed the 3.6 ms p95 lateness:
the first generated frame is never scheduled in the past. The 3-slot decoder
ring removed almost all lease-pressure CPU fallbacks.

## What was implemented for parity

- GPU shared-texture input is now the **default** for 1080p/1440p DLSS SR +
  DLSS-G; `BRP_AI_GPU_INPUT=0` forces the CPU transport.
- Fixed the real GPU-input bug: `DuplicateHandle` creates a handle in the
  **worker** process, so the engine must not `CloseHandle` that numeric value in
  its own process. The old code closed unrelated local handles, including the
  shared fence, which caused intermittent duplicate/open failures.
- Worker-side shared-texture/fence cache with `CompareObjectHandles` identity,
  bounded to four entries.
- Retired decoder rings are retained for the session; a frame in the delivery
  path can never reference a closed handle.
- GPU-input errors are frame-scoped: the worker stays alive, the input lease is
  released, and only three failures in five seconds downgrade the session.
- Three decoder ring slots instead of two.
- Live adaptive DLSS-G multiplier without a worker restart
  (`NvDlssFg::SetMultiplier` + per-frame IPC field).
- `FgMultiplierCapFor` no longer collapses 30 fps on 144 Hz to 2x; it returns
  the highest multiplier that fits the panel.
- P95 readiness budget, need-by extension, 1 ms base lead, stale generated-frame
  rejection, worker output-set release and immediate hung-worker kill.
- Color contract and conservative SDR gate; HDR output remains disabled.
- Runtime manifest and release preflight.

## Remaining gaps

- **NR**: CPU transport and a different runtime; 27.7 ms worker delivery at
  1080p versus Veyra's published 3.2 ms SF NR on an RTX 5070. A GPU-resident NR
  runtime and shared-texture protocol are required. Veyra's NR DLLs/models are
  not redistributable.
- **HDR**: no 10-bit/PQ presentation, HDR metadata or real HDR display test.
- **4K**: real 4K PS5/display validation is absent; native 4K with SR downscale
  cannot use the current GPU-input contract.
- **VFG/AMD 8x**: no redistributable VFG runtime; FSR-G remains 2x.
- **1:1 deblur**: no model/runtime.
- **Content dedup on GPU input**: the decoder's CPU signature is bypassed. A
  30 fps game in a 60 fps container is processed twice on the GPU path. This is
  a quality/perf gap; the CPU path retains dedup.
- **Worker startup**: ~6 s; no background prewarm/swap.
- **Authenticode**: no legitimate code-signing certificate; setup is
  `NotSigned`.

## Sources

- Veyra 2.2.3 README and release notes, `Likely7/Veyra-NRVideo`, reviewed
  2026-12-02. Documentation only; no code or binaries imported.
- Veyla synthetic worker probe, `tools/ai_worker_probe`.
- Veyla real PS5 logs, 2026-12-02.
- Veyla `docs/50-ai-pipeline.md`, `docs/KNOWN_LIMITATIONS.md`.
