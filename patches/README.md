# Tracked vendor patches

`vendor/chiaki-ng` is a git submodule. Veyla's transport changes are kept in a
patch instead of a dirty submodule so a clean checkout can reproduce the
binary.

| Item | Value |
|---|---|
| Submodule | `vendor/chiaki-ng` |
| Upstream | `https://github.com/chiaki-ng/chiaki-ng.git` |
| Base commit | `43728af2e639fecb8a7af1cd68c29820a40de973` |
| Patch | `patches/chiaki-ng-veyla-beta20.patch` |
| Patch SHA256 | `9692CC1CA541BCAA2A5CBF3A2278C91DD1ADCD611F7ABB8DCB2DB70818EFF634` |

## What the patch changes

It is cumulative against the reachable upstream base and preserves the four
formerly local Chiaki commits:

- MSVC fixes replacing C99 VLAs in `regist.c`, `rudp.c`, `session.c` and
  `ctrl.c`.
- The mbedTLS HMAC-SHA256 buffer correction in `rpcrypt.c`.
- The experimental Takion v20 A/V parser and `BRP_TAKION20` handshake gate.
- Veyla's `receive_window` plumbing through `ChiakiConnectInfo`, the session
  and Takion connect info.
- The advertised Takion `a_rwnd` / `SO_RCVBUF` initialized from that window.
- The 80/20 EWMA packet-loss report.

## Reproduce

```powershell
git submodule update --init --depth 1
git -C vendor/chiaki-ng checkout 43728af2e639fecb8a7af1cd68c29820a40de973
git -C vendor/chiaki-ng submodule update --init --depth 1 `
  third-party/nanopb third-party/jerasure third-party/gf-complete
cmake -S . -B build
# Configure applies the patch if it is not already present.
```

The three nested submodules are required by `brp_session`. The other chiaki-ng
submodules (Android, Switch, tests, curl, Steam tools) are not used by this
build and do not need to be initialized.

The configure step checks the reverse patch first, so an already-applied tree is
not modified twice. If the submodule contains unrelated local changes, CMake
stops with an explicit error instead of silently building a different source.
