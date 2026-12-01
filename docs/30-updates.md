# 30 - Unified installer and updates

Status: Veyla 3.0.0 uses one installer for initial install, updates, repair and
uninstall. There is no separate patch application engine.

## Operating modes

The same `veyla-setup.exe` executable accepts:

| Mode | Invocation | UI |
|---|---|---|
| Install | double-click, or `--mode=install` | full wizard |
| Update | `--mode=update --dir=<install> --wait-pid=<pid> --version=<version>` | compact progress |
| Repair | `--mode=repair --dir=<install>` | verify/restore confirmation |
| Uninstall | `--mode=uninstall --dir=<install>` | confirmation + optional user-data removal |
| Maintenance | running the installed `veyla-setup.exe` | Repair / Uninstall |

Unknown arguments are rejected. Update/repair/uninstall require an existing
installation manifest; an arbitrary `--dir` cannot trigger destructive work.

## Installer package

`tools/build_installer.ps1` builds `Veyla-<version>-setup.exe` from the packaged
payload. The setup contains:

- A GPUI wizard using the Veyla theme.
- A ZIP payload of the Release folder.
- `install-manifest.txt` with the SHA-256 and size of every installed file.
- `install-manifest.sig`, an RSA signature of the manifest.
- A `VYLSET01` footer with the embedded payload offset and length.
- A detached `Veyla-<version>-setup.exe.sig` for the application's pre-launch
  check (version + setup SHA-256 + RSA signature).

The signing private key is not in the repository. Packaging requires
`-SigningKey` and fails without it. The installer and engine embed only the
public key. The same build can also Authenticode-sign the three payload
executables and the final setup; see
[`31-release-signing.md`](31-release-signing.md). Authenticode is applied
before the manifest is hashed and the detached `.sig` is written last, so the
two signature layers cannot invalidate each other.

## In-app update flow

1. Settings > Updates checks GitHub Releases. The check finds the exact
   `Veyla-<tag>-setup.exe` and `Veyla-<tag>-setup.exe.sig` assets; a release
   without the signature asset is rejected instead of silently doing nothing.
2. Veyla downloads both into `%TEMP%`.
3. The engine verifies the signed setup hash, version and `VYLSET01` footer
   before reporting the package as ready. A cached pair is re-verified and
   discarded if it belongs to an older build; a truncated or corrupt download
   is removed immediately.
4. The user presses Install; if a Remote Play session is active, the engine
   refuses with "Disconnect before installing an update." The launcher also
   blocks the action while its status says streaming.
5. The setup starts, confirms the hand-off with the `update-launched` bridge
   event, and only then does Veyla quit. A rejected package or a setup launch
   failure leaves Veyla open with the error.
6. The downloaded setup opens in compact update mode and waits for the
   launcher/engine/worker to exit.
7. The installer verifies its embedded manifest, stages changed files, backs up
   only changed/obsolete files, applies them with file-level replacement, and
   verifies every installed hash.
8. On success it records the version, updates shortcuts/registry if needed and
   offers to restart Veyla. On failure it restores the backup and writes
   `update-failed.txt` plus `%TEMP%\veyla-setup.log`.

The setup is downloaded to `%TEMP%`, so the installed `veyla-setup.exe` can be
replaced while the update runs. That is the installer self-update path.

## Repair

Repair uses the same payload and manifest. It verifies every file, replaces
missing or corrupt files, and leaves settings/profiles untouched. If the
installed manifest itself is missing or invalid, run the setup again; repair
will restore a verified installation from the embedded payload.

## Uninstall

Uninstall requires the signed installed manifest and removes only files named
in it, plus the installer/manifest/state files. It removes installer-created
Start Menu/Desktop shortcuts only when their target points inside the install
folder, removes the HKCU Installed Apps registration, and leaves
`%APPDATA%\BetterRemotePlayNext` intact by default. A separate, explicit
checkbox removes that settings folder.

Because a running uninstaller cannot delete its own executable, an uninstall
started from the installed folder copies the setup to `%TEMP%`, relaunches it
with `--from-temp`, and the temp copy removes the installation and schedules
its own deletion.

## Shortcuts and registration

- Default install: `%LOCALAPPDATA%\Programs\Veyla` (per-user, no elevation).
- Start Menu: `%APPDATA%\Microsoft\Windows\Start Menu\Programs\Veyla.lnk`.
- Desktop: `%USERPROFILE%\Desktop\Veyla.lnk`.
- Installed Apps: `HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\Veyla`,
  with Uninstall and Modify (repair) commands.
- Taskbar pinning is not forced; the completion screen explains the supported
  right-click > Pin to taskbar action.

## Validation

Covered by `installer` engine tests run headlessly:

- clean install to a custom path;
- shortcut and registry creation;
- repair of a deleted worker;
- update from beta20 to beta21 with unchanged files preserved;
- downgrade rejection;
- failed read-only file replacement and rollback;
- uninstall preserving `%APPDATA%`, with self-copy from the installed folder;
- signed hash verification probe (valid, wrong version and tampered setup).

The in-app path was exercised against a loopback staging release with the real
engine and launcher: the check found beta21, the signed setup and `.sig` were
downloaded, the UI moved to ready, the hand-off quit the launcher, the setup
applied the update, and the restarted app displayed `Veyla 3.0.0-beta21`.
Negative staging cases rejected a missing signature, an invalid signature, a
wrong version, a corrupted setup and a truncated download.

The test endpoint override is compile-time only:

```powershell
cmake -S . -B build-perf -DBRP_UPDATE_TEST_API_BASE=http://127.0.0.1:8765
```

It accepts loopback HTTP URLs only and is empty in every release build. The
normal build continues to use `https://api.github.com`.

The active-stream install rejection is covered by seven foundation-test cases
for the engine predicate and a launcher unit test for `Status::is_live()`.
It was also exercised against a live PS5 session: the update was available and
downloaded while streaming, Install was rejected with the actionable message,
no setup process started, and the stream continued. After disconnect, the
isolated staging install accepted the update and restarted at beta21.
