# 52 - Two-package distribution architecture

> Beta23 adds the signed automatic dependency manager and optional AI runtime
> packs. See [53-beta23-dependency-manager.md](53-beta23-dependency-manager.md).
> The Beta22 artifact names and measurements below remain historical.

Veyla ships two official packages. They contain the **same application
payload**, worker binaries, runtimes and defaults. Only acquisition differs.

| Package | Size | Purpose |
|---|---:|---|
| `Veyla-3.0.0-beta22-Online-Installer.zip` | ~0.28 MB | Small GUI bootstrap; downloads the signed setup from the immutable GitHub release |
| `Veyla-3.0.0-beta22-Offline-Full.zip` | ~156 MB compressed | Complete extract-and-use payload; no internet required |
| `Veyla-3.0.0-beta22-setup.exe` | ~165 MB | Signed full setup used by the online bootstrap and by updates |
| `Veyla-Release-Manifest.json` + `.sig` | small | Signed release metadata and artifact hashes |
| `Veyla-Components-3.0.0-beta22.json` + `.sig` | ~33 KB | Signed component inventory: versions, files, sizes, SHA-256, licenses, dependencies, sources and archives |
| `components\Veyla-3.0.0-beta22-component-*.zip` | 7 archives | Independently hashed component payloads for verification/future selective repair |
| `Veyla-3.0.0-beta22-source.zip` + `.sha256` | ~49 MB | Corresponding source for the AGPL build |
| `Veyla-3.0.0-beta22-provenance.json` / `.md` | small | Commit, toolchain, binary and artifact hashes; Authenticode status |
| `Veyla-3.0.0-beta22-SHA256SUMS.txt` | small | SHA-256 for every published release asset |

## Online Installer

The ZIP contains:

- `Veyla-Online-Setup.exe` - the shared bootstrap/Initial Setup binary (~0.55 MB)
- `bootstrap.json` - the immutable release manifest URL and signature URL
- `README.txt`

The bootstrap is a **GUI-subsystem** executable with a native Windows progress
dialog. Double-clicking it never opens a console, CMD, PowerShell or terminal
window. It does not spawn a shell; downloads use WinHTTP in-process. The full
GPUI setup takes over for the welcome, compatibility, installation and finish
screens. `--headless` remains available for automated validation and writes to
redirected stdout/stderr.

Workflow:

1. Extract and run `Veyla-Online-Setup.exe`.
2. Bootstrap downloads `Veyla-Release-Manifest.json` and its RSA signature.
3. It verifies the manifest with the embedded Veyla release public key.
4. It downloads the setup named by the signed manifest, with progress and
   cooperative cancellation; a partial file is kept for resume.
5. It verifies the setup SHA-256 against the signed manifest.
6. It starts the signed setup with `--mode=install --dir=<target>`.
7. The setup verifies its embedded install manifest, installs atomically, and
   verifies every file.
8. The setup's finish screen launches Veyla unless `--no-launch` was requested.

Downloads resume through HTTP Range when the server supports it. A cached
setup is reused only when its SHA-256 matches. Nothing is executed before both
the manifest signature and the artifact hash verify.

## Offline Full ZIP

The ZIP contains:

- `Veyla\` - the complete application payload, including the signed
  `install-manifest.txt`, `install-manifest.sig` and `install-state.txt`
- `Veyla-Launcher.exe` - the shared Initial Setup/verifier (same GUI bootstrap)
- `README.txt`

Workflow:

1. Download.
2. Extract to a writable folder.
3. Run `Veyla-Launcher.exe`.
4. A native progress window verifies every payload file against the signed
   manifest. No console window is shown.
5. It launches `Veyla\veyla.exe`.

No internet, GitHub access, setup download or developer tool is required.
Settings remain in `%APPDATA%\BetterRemotePlayNext` so a new Offline ZIP can be
extracted beside the old one without losing user configuration.

## Shared Initial Setup

Both packages use `veyla-bootstrap` (the `Veyla-Launcher.exe` /
`Veyla-Online-Setup.exe` binary):

- auto-detects an extracted payload or `bootstrap.json`;
- verifies the signed install manifest and every file offline;
- verifies the signed release manifest and setup hash online;
- is idempotent: a complete, matching installation is launched directly;
- refuses unsafe manifest paths and mismatched versions;
- never silently downgrades an existing working installation (the full setup
  enforces the same rule);
- runs as a GUI process with a native progress/error surface, and never opens a
  console window in normal operation, failure recovery or cancellation.

The full setup remains the single install/update/repair/uninstall engine for
managed installations. The bootstrap is the lightweight entry point.

## Release manifest

`Veyla-Release-Manifest.json` contains:

- product, version, channel, protocol, architecture and Windows requirement;
- setup file, URL, size, SHA-256 and detached signature URL;
- source archive and parity-matrix hashes;
- online/offline package names, sizes and hashes when present.

`Veyla-Release-Manifest.json.sig` is a base64 RSA PKCS#1 v1.5 SHA-256 signature
over the exact JSON bytes. The public key is embedded in the bootstrap and the
setup. The private key is not in the repository.

The component manifest uses the same detached-signature scheme. It names seven
components (`app-core`, `ai-worker`, `ffmpeg`, `graphics-runtime`, `vc-runtime`,
`fonts`, `documents`), their versions, architectures, dependencies, licenses and
official upstream source URLs, plus every installed file with size and SHA-256.
The optional user-supplied DLSS-G proxy and NeuralScreen runtime are listed as
non-required, non-redistributable components.

## Updates and repair

- Managed installations use the existing in-app GitHub release discovery and
  the signed `Veyla-<version>-setup.exe` + `.sig` pair. The updater downloads,
  verifies, stages and launches the setup; active streams block installation.
- The setup applies only files whose size or SHA-256 differs. A Beta21 -> Beta22
  update wrote 7 changed files and left the other verified files untouched.
- `--mode=repair` restores missing or corrupted files from the signed embedded
  payload with backup/rollback. A two-file corruption test restored exactly 2
  files; an immediate second repair wrote 0 files.
- Offline deployments update by extracting a newer Offline Full ZIP into a new
  folder. Settings are shared through `%APPDATA%` and are preserved.
- The online bootstrap reuses a verified cached setup and skips the download
  when the installed version already matches and its manifest verifies.
- The signed component inventory is the machine-readable dependency source of
  truth. The current setup transport still carries the complete signed payload;
  component ZIPs are published and hashed so selective component transport can
  be enabled without changing the trust root. Repair on an existing managed
  installation needs no download at all.

## Dependency audit

`tools/audit_dependencies.ps1` inspects every PE file in the payload with
`dumpbin /dependents` and fails if a direct import is neither app-local nor a
Windows system DLL.

Current result:

- 46 PE files audited in `dist\Veyla`.
- All direct imports are app-local or Windows system DLLs.
- App-local: FFmpeg 9.x, MSVC 14.x runtime, Agility SDK D3D12Core, AMD FSR
  signed DLLs, NVIDIA `nvngx_dlss.dll`, fonts and application binaries.
- Not redistributed: NeuralScreen worker/DLL, DLSS-G proxy, user NR models.
  These remain user-supplied through `runtime-import` or `BRP_NR_DIR`.
- `icuuc.dll` is a Windows 11 system DLL; the supported OS is Windows 11 x64.

## Validation

- Clean headless install to an isolated temporary folder: 44 payload files
  written, version `3.0.0-beta22`, setup/manifest present.
- Repair after corrupting one font and deleting one license file: exactly 2
  files restored; a second repair wrote 0 files; all 44 manifest hashes matched.
- Failed-update rollback: a locked `veyla.exe` made the update fail with access
  denied. The setup restored every Beta21 payload file (0 hash mismatches),
  kept version `3.0.0-beta21`, and wrote `update-failed.txt` with
  `Rollback: ok`. A subsequent repair installed Beta22 with all 44 hashes valid.
- Beta21 -> Beta22 update in an isolated folder: 7 changed files written,
  version `3.0.0-beta22`, 48 installed files including setup/manifest/state.
- Online bootstrap against a local HTTP release server: manifest signature
  verified, 164 MB setup downloaded, SHA-256 verified, signed setup installed
  44 files, version `3.0.0-beta22`; a second run verified the install and did
  not run the installer again.
- Interrupted-download resume: the server closed the first setup response
  after 1,048,576 bytes. The bootstrap kept that partial file, reported
  `Download is incomplete`, and the second run sent
  `Range: bytes=1048576-`; the server returned 206, the SHA-256 matched and the
  install completed with 44 files.
- Bootstrap binary check: PE subsystem 2 (Windows GUI), Common Controls v6
  manifest present, native `Veyla Setup` progress window opens and closes
  without a console. Headless mode still writes to redirected stdout/stderr.
- Offline ZIP extracted to a clean temp folder; launcher verified all 44 files
  and exited successfully without internet.
- Isolated setup install and isolated Beta21 -> Beta22 update both passed.
- `dist\Veyla` and `dist\offline-stage\Veyla` payload hashes are identical for
  all 44 application files.
- Dependency audit passed for both packages.

## Known limitations

- The online bootstrap and app updater currently download the **full signed
  setup**, not per-component deltas. The signed component inventory and hashed
  component ZIPs are included so selective transport can be enabled without
  changing the trust model. The current repair path uses the signed embedded
  payload and downloads nothing.
- The online bootstrap resumes a partial setup through HTTP Range. The in-app
  updater verifies and stages the full setup but restarts the transfer if its
  download is interrupted; it does not resume yet.
- The bootstrap manifest URL is pinned to the package's immutable release tag.
  It does not query GitHub "latest" itself; the app's update service performs
  channel discovery.
- Authenticode is still `NotSigned`; the RSA release signature is the
  application trust root. No fake publisher identity is used.
- Offline user settings are stored in `%APPDATA%` rather than beside the
  extracted binaries, by design, to preserve them across ZIP upgrades.
- The online package needs internet only during installation/update. The
  installed application runs offline.
