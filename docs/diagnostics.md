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
| `present_misses` | Scanout | Refresh cycles that repeated the previous picture. Expected for 30 fps content on a 120/240 Hz display; not a frame drop. |
| `present_fail` | DXGI (DX12 only) | Failed `Present` calls on the native DX12 stream surface. The D3D11 fallback does not expose a Present result, so it logs `n/a (D3D11)` and publishes `present_fail_valid=false`; zero is not proof there. |
| `shown_fps` | Presentation | Measured presented rate. |

## Approximate decomposition

For a single frame, the closest available decomposition is:

`encwait + decode + decoded age + present_lag`

Each term is measured at a different stage and may be averaged over different
windows. Do not present their sum as an exact end-to-end latency.

## Known limitations

- Packet arrival is not exposed by chiaki's video callback; the first tracked
  timestamp is compressed access-unit enqueue.
- DXGI present-to-scanout can be unavailable or negative; negative values are
  clamped to zero for display.
- `present_misses` is not packet loss and not decoded-frame loss.
- Simulation scripts under `tools/` are policy models, not hardware results.
