# Clean-build warning triage

Reference build: clean clone at `3efc438b55e864f47b9d58784fdcaa1d74ec01f2`,
Visual Studio 17 2022, x64 Release, 2026-11-30.

This is a static record only. No warning below was fixed in this stage.

## Configure

| Warning | Class | Triage |
|---|---|---|
| mbedTLS `cmake_minimum_required` below 3.10 is deprecated | third-party warning | Not actionable here; revisit when the pinned mbedTLS is updated. No runtime impact. |
| `git apply` whitespace warning at patch line 191 | existing application warning / patch hygiene | Potentially actionable; clean the patch formatting in a separate change. No runtime impact. |

## Engine

| Warning | Count | Class | Triage |
|---|---:|---|---|
| `MSB8029` intermediate/output directory under `%TEMP%` | 38 | build environment warning | Not a source defect. Building outside the temporary directory removes it. No runtime impact. |
| `C4244` in `src/next/config/settings.cpp` | 2 | existing application warning | Potentially actionable. An `int64` value is narrowed to `int` before the frame-generation clamp. Requires runtime investigation only for out-of-range/corrupt config values. |
| `C4244` in FFmpeg `libavutil/common.h` | 8 | third-party warning | Not actionable locally; header-macro conversion warnings. No runtime impact. |
| `C4311` pointer truncation in gf-complete | 9 | third-party warning | Potentially actionable. The code casts `void*` to `unsigned long`; requires runtime investigation only if FEC behavior is suspect on 64-bit addresses. |
| `LNK4006` duplicate cauchy symbols | 5 | third-party warning | Potentially actionable build selection: both `cauchy.c` and `cauchy_best_r6.c` are present. Requires runtime investigation only if FEC behavior is suspect. |
| `LNK4006` duplicate `chiaki_rp_*` strings | 2 | existing application warning | Potentially actionable: `session.obj` and `rp_strings.obj` define the same symbols. Link succeeds; no runtime investigation yet. |
| `C4067` in `src/app/app.cpp:13` | 1 | existing application warning | Potentially actionable. A literal backtick-`n` sequence sits between the `<cstdarg>` and `<cstring>` includes instead of a newline. Compilation succeeded; fix as source hygiene. |
| `C4456` in `src/next/update/update_service.cpp:818` | 1 | existing application warning | Potentially actionable. An inner `url` shadows an outer declaration. No runtime investigation needed. |

## UI

| Warning | Class | Triage |
|---|---|---|
| 26 dead-code/unused warnings | existing application warning | Potentially actionable cleanup; no runtime impact. |
| `refining_impl_trait_reachable` at `src/app.rs:2529` | existing application warning | Potentially actionable for future Rust compatibility; no current runtime impact. |
| `proc-macro-error2 2.0.1` future-incompatibility notice | third-party warning | Potentially actionable dependency update; no current runtime impact. |

## Runtime investigation

Only the gf-complete pointer truncation and the duplicate cauchy implementation
are flagged for runtime investigation, and only if FEC anomalies appear. The
other warnings are compile/link hygiene, environment noise, or third-party
header/toolchain notices.
