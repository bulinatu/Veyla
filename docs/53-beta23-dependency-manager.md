# 53 - Beta23 dependency manager

Beta23 adds a single signed dependency/repair path for required components and
optional AI runtime packs.

## Required components

`Veyla-Components-<version>.json` + `.sig` is the authoritative inventory.
Every required component has a version, architecture, dependencies, archive
URL, file sizes and SHA-256 values.

`--mode=dependencies` performs:

1. Verify the component manifest RSA signature.
2. Compare every required file with its declared size and SHA-256.
3. Select only components with missing, corrupted or outdated files.
4. Order the work by component dependencies.
5. Download the component archive into
   `%LOCALAPPDATA%\Veyla\dependency-cache`, resuming a partial download with
   HTTP Range when the server supports it.
6. Verify the archive size and SHA-256 before opening it.
7. Extract only inventory files, verify each one, back up replaced files, and
   atomically replace them.
8. Verify every required file again. On failure, remove newly created files and
   restore the backup.
9. Skip all work when every required file is already valid.

The setup runs this after install, update and repair. If a signed component
manifest is not supplied, the setup tries the release URL for its own version.
An unreachable manifest is only a warning when the embedded payload already
installed successfully, so an offline setup cannot be turned into a partial
install by a network failure.

## Offline packages

Offline Full packages now contain:

- `components\Veyla-Components-<version>.json` + `.sig`
- the seven component ZIPs
- the same signed payload

`Veyla-Launcher.exe` verifies the inventory first and repairs required files
from the local ZIPs before verifying the install manifest. No internet is used.

## Optional AI runtime packs

The signed inventory also pins two **upstream** runtime packs. They are not
included in Veyla binaries or source:

| Pack | Version | Archive SHA-256 | Purpose |
|---|---|---|---|
| `neuralscreen` | 2.7.0 | `84b7adc1de71fc0f16ac8dd58be033bd7df91b81b752f066a1de7f63ac7d33c7` | NR worker + NVIDIA DLSS NR runtime |
| `dlssg-sm86` | 0.4.2 | `492bbd0c8429af27cf74dabcd51f733c56993d0e2ccf176c503c19ef090b2133` | modern `version.dll` FG proxy, backend, kernels and 310.9.16 runtime |

The online installer downloads them from the official NeuralScreen and
DLSSG-SM86 GitHub releases only after verifying the pinned SHA-256. Extracted
files are merged into `<install>\nr\native`; an existing `dlssg_sm86.ini` is
preserved. The whole `nr` tree is swapped through a staging directory with a
rollback copy, and `nvngx_dlssg.dll` is staged beside the application.

The packs are non-redistributable upstream artifacts. Veyla records their URLs,
hashes and licenses in `licenses\AI-RUNTIME-NOTICE.txt` and never bundles them.
Offline AI provisioning therefore requires a locally supplied pack; the offline
package can still repair all Veyla-owned required components.

## Verification

- RTX 4090, 1080p -> 1440p, `ai_worker_probe --proxy --nr`:
  `ready=1 sr=1 fg=1 proxy_present=1 mapped=1 ready=1 requested=4 effective=4
  max=6 generated=3 nr=1`.
- NeuralScreen worker: 20 frames processed, nonzero output, ~12.7 ms average.
- Component repair from a corrupted font; second run no-op.
- Interrupted component download resumed with `Range: bytes=524288-`.
- Offline launcher repaired a corrupted font from the bundled component ZIP and
  then verified the whole payload.
- Engine startup reports `proxy_supported=true`, `proxy_present=true`,
  `nr_runtime=true`, `nr_runtime_valid=true`, `dlss_fg_multi=true`.

Unverified here: clean Windows VM install, Beta22 -> Beta23 setup/in-app update
(the running installed app blocks the setup process guard), and RTX 20/30
hardware. See `docs/49-release-notes-3.0.0-beta23.md` for the honest boundary.
