# 31 - Release signing

Veyla uses two independent signatures. They answer different questions and
must not be confused:

| Signature | Covers | Purpose | Key |
|---|---|---|---|
| Authenticode | `veyla.exe`, `veyla-engine.exe`, `veyla-ai-worker.exe`, the final setup | Windows publisher identity and SmartScreen/reputation path | Code-signing certificate in the Windows certificate store, token or HSM |
| Veyla release RSA | `install-manifest.txt` inside the payload, and the detached setup metadata (`version`, setup SHA-256) | In-app package authenticity and version binding, independent of Windows trust | RSA-3072 release key, offline |

The in-app updater checks the detached Veyla signature and the `VYLSET01`
footer before starting the setup. The setup then checks its embedded manifest
signature before changing files. Authenticode is checked by Windows when the
executables are launched; it does not replace either update check.

## Certificate requirements

Use a publicly trusted Windows code-signing certificate:

- Digital Signature key usage and the Code Signing extended key usage.
- A certificate chain that reaches a root trusted by current Windows.
- SHA-256 file and timestamp digests.
- A private key held in a hardware token/HSM or a non-exportable
  certificate-store key. Do not keep an exportable production key on a build
  share.
- A trusted RFC 3161 timestamp service. The default in the build script is
  `http://timestamp.digicert.com`; change it only to another trusted service.

An OV or EV certificate removes the "Unknown publisher" identity but does not
guarantee instant SmartScreen reputation. Reputation is earned over time.
A self-signed certificate is not a release certificate and must not be used to
claim SmartScreen trust.

## One-pass signed build

Authenticode must run in this exact order, otherwise the hashes in the
manifest or the detached `.sig` become stale:

1. Build the engine, launcher, worker and installer.
2. Build the payload folder with `tools\package_release.ps1 -NoZip`.
3. Run `tools\build_installer.ps1` with the Authenticode certificate.
   It signs the three payload executables **before** hashing the manifest,
   appends the payload, signs the final setup, verifies every signature, and
   only then writes the detached `.sig` over the signed setup bytes.
4. Publish `Veyla-<version>-setup.exe` and
   `Veyla-<version>-setup.exe.sig` together.

Example with a certificate already installed in the current user's store:

```powershell
powershell -File tools\build_installer.ps1 `
  -Version 3.0.0-beta22 `
  -SigningKey C:\secure\veyla-release-key.b64 `
  -AuthenticodeThumbprint 0123456789ABCDEF0123456789ABCDEF01234567 `
  -TimestampUrl http://timestamp.digicert.com
```

Example with a PFX. The password is a `SecureString`; the script converts it
only for the `signtool` invocation and zeroes the unmanaged copy afterwards:

```powershell
$pfxPassword = Read-Host "PFX password" -AsSecureString
powershell -File tools\build_installer.ps1 `
  -Version 3.0.0-beta22 `
  -SigningKey C:\secure\veyla-release-key.b64 `
  -AuthenticodePfx C:\secure\veyla-codesign.pfx `
  -AuthenticodePfxPassword $pfxPassword
```

Do not pass a PFX password as a plain-text command-line argument in a shared
shell history or CI log.

If no certificate is supplied, the build still succeeds but prints
`Authenticode: not signed`. The setup is then a valid Veyla-signed package but
not a Windows publisher-signed executable; SmartScreen may warn.

## Verification

```powershell
# Every executable and the setup must be Valid, not just present.
Get-AuthenticodeSignature .\dist\Veyla\veyla.exe |
  Format-List Status, StatusMessage, SignerCertificate
Get-AuthenticodeSignature .\dist\Veyla\veyla-engine.exe |
  Format-List Status, SignerCertificate
Get-AuthenticodeSignature .\dist\Veyla\veyla-ai-worker.exe |
  Format-List Status, SignerCertificate
Get-AuthenticodeSignature .\dist\Veyla-3.0.0-beta22-setup.exe |
  Format-List Status, SignerCertificate

# `signtool verify /pa /all` is the stronger check; it validates the chain
# and the timestamp. The build script runs it automatically when signing.
signtool verify /pa /all .\dist\Veyla-3.0.0-beta22-setup.exe

# The Veyla update signature must still match the signed setup bytes.
.\build-perf\Release\update_verify_probe.exe `
  .\dist\Veyla-3.0.0-beta22-setup.exe `
  .\dist\Veyla-3.0.0-beta22-setup.exe.sig `
  3.0.0-beta22
```

Do not distribute a standalone ZIP that was built before Authenticode
signing. The supported release artifacts are the setup and its `.sig`; the
installed payload executables are signed because the setup signs them before
building the manifest.

## Update RSA key security

The update key is separate from Authenticode:

- The private key is not in the repository, the payload, the setup or the
  application logs. It is supplied to `tools\build_installer.ps1` through
  `-SigningKey` and should live on offline media or in an HSM-backed workflow.
- The public modulus/exponent are embedded in
  `src/next/update/release_key.h` and `installer/src/release_key.rs`. They
  must match; the installer and engine verify with the same key.
- The manifest signature inside the setup covers every installed file.
  The detached `.sig` covers `version + "\n" + setup SHA-256`, binding the
  package to the exact release tag.
- The private key must never be copied into `dist`, `installer/target`, a
  source package, a build log or this repository.

### Rotation and recovery

The current format embeds one public key, so rotation is a release operation:

1. Keep the old private key available until the transitional release is out.
2. Build and sign a transitional release with the old key, with the new public
   key compiled into the launcher/engine and installer. Users must install that
   release before later packages signed only by the new key can update them.
3. Switch the build signing key to the new private key.
4. Keep old public keys only as long as needed to verify existing downloads;
   never accept a package whose detached signature does not match the embedded
   key of that binary.

If the update key is lost, existing installations cannot verify new packages.
Restore from the offline backup. If it is compromised, publish an emergency
release through the old channel and an out-of-band download, rotate the key,
and treat every package signed after the compromise as untrusted. The current
single-key format has no online revocation list; document any future key ring
before changing the format.

Authenticode rotation is independent: renew the certificate, rebuild and
re-sign affected files, and keep trusted timestamps so already-signed builds
remain verifiable after the certificate expires.

## Current release status

No production code-signing certificate is available in this environment. The
setup currently reports `NotSigned`. It is validly signed by the Veyla release
RSA key and verified by `update_verify_probe`, but the Windows Authenticode
condition remains open until a legitimate certificate is supplied.

The Beta21 release used the recovered offline release RSA key. The Beta22
release candidate uses the same key. Its public modulus/exponent were verified
against both `src/next/update/release_key.h` and `installer/src/release_key.rs`
before signing. The private key remains outside the repository in the secure
release location and is never included in the payload, source archive, logs or
release assets. No production Authenticode certificate is available, so the
Beta22 executable identity remains `NotSigned`; the RSA-signed update chain is
independent of that Windows publisher identity.
