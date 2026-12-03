# Veyla 3.0.0-beta23 - dependency-complete release candidate

Status: **local RC, not published**. No commit, tag, push or release upload has
been performed from this branch.

## Dependency manager

- A signed `Veyla-Components-<version>.json` inventory now drives component
  verification and repair.
- Required components are checked by size and SHA-256; valid files are skipped.
- Missing or corrupted components are downloaded from their immutable release
  URLs with HTTP Range resume, verified before extraction, staged, applied with
  backup/rollback, and verified again afterwards.
- `--mode=dependencies` repairs only the inventory without reinstalling the
  full application.
- Fresh setup installs, updates, in-app setup hand-offs and repair run the same
  dependency manager. Setup attempts the signed release inventory automatically;
  a network failure is a warning when the embedded payload is already complete.
- Offline Full packages include the signed component inventory and component
  ZIPs, so `Veyla-Launcher.exe` can repair a required file without internet.

## AI runtime completeness

- NeuralScreen **2.7.0** (NR worker and NVIDIA DLSS Neural Rendering runtime)
  and DLSSG-SM86 **0.4.2** (FG proxy, backend, kernels and NVIDIA 310.9.16
  runtime) are defined as optional runtime packs in the signed inventory.
- The online installer downloads both packs from their official upstream
  releases, verifies the exact archive SHA-256 values, extracts only the
  required files, and installs them into `<install>\nr\native` with rollback.
- Existing user files, including a customized `dlssg_sm86.ini`, are preserved.
- The packs are **not redistributed by Veyla**; `licenses\AI-RUNTIME-NOTICE.txt`
  records the upstream URLs, hashes and license position.
- On RTX 20/30/40, DLSSG-SM86 0.4.2 supplies the modern `version.dll` proxy used
  for frame-generation multipliers above 2x. RTX 50 keeps native MFG.

## Verification performed

- `ai_worker_probe --proxy --nr` on RTX 4090, 1080p -> 1440p, requested 4x:
  `ready=1 sr=1 fg=1 proxy_present=1 mapped=1 ready=1 requested=4 effective=4
  max=6 generated=3 nr=1`.
- NeuralScreen worker probe with the downloaded 2.7.0 runtime: 20 processed
  frames, about 12.7 ms average, nonzero output.
- Component repair from a corrupted font: exactly `fonts` repaired; a second
  run reported no work.
- Resumable component download: first HTTP response cut at 524,288 bytes; the
  next run sent `Range: bytes=524288-`, completed the 2,222,361-byte archive,
  verified it and repaired the font.
- Offline Full ZIP: Launcher verified the payload, repaired the same corrupted
  font from the bundled signed component ZIP, then verified every payload file.
- Beta23 engine startup: bridge reports `3.0.0-beta23`,
  `proxy_supported=true`, `proxy_present=true`, `nr_runtime=true`,
  `nr_runtime_valid=true`, `dlss_fg_multi=true`, max multiplier 6.

## Not verified yet / known limitations

- A clean Windows VM install was not available. Testing used this Windows
  installation with the existing Veyla process running, which blocks the setup
  process guard.
- Beta22 -> Beta23 setup update and in-app update hand-off were not executed
  because the normal installed Veyla instance was running.
- RTX 20/30 real-hardware MFG was not tested. The 0.4.2 upstream release lists
  RTX 20/30/40 support; this pass tested RTX 4090 only.
- NeuralScreen/DLSSG-SM86 files remain upstream-licensed, non-redistributable
  artifacts and are downloaded, not bundled. Offline AI runtime provisioning
  requires a locally supplied pack.
- Neural Rendering remains CPU-transport and has the known flat-depth /
  estimated-motion limitations. NR is not performance-parity with Veyra SF NR.
- Authenticode is still unavailable (`NotSigned`); RSA release signatures are
  the trust root.
