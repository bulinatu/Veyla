# Tracked vendor patches

`vendor/chiaki-ng` is a git submodule. Veyla's transport changes are kept in a
patch instead of a dirty submodule so a clean checkout can reproduce the
binary.

| Item | Value |
|---|---|
| Submodule | `vendor/chiaki-ng` |
| Upstream | `https://github.com/chiaki-ng/chiaki-ng.git` |
| Base commit | `941717ce7193b19c2a7b8204ba3c649f8960fae2` |
| Patch | `patches/chiaki-ng-veyla-beta20.patch` |

## What the patch changes

- Adds `receive_window` to `ChiakiConnectInfo`, the session copy, and Takion
  connect info.
- Uses it for the advertised Takion `a_rwnd` and `SO_RCVBUF`.
- Initializes the Takion init payload from the actual window instead of the
  compile-time constant.
- Smooths the reported packet loss with an 80/20 EWMA.

## Reproduce

```powershell
git submodule update --init --depth 1
git -C vendor/chiaki-ng checkout 941717ce7193b19c2a7b8204ba3c649f8960fae2
cmake -S . -B build
# Configure applies the patch if it is not already present.
```

The configure step checks the reverse patch first, so an already-applied tree is
not modified twice. If the submodule contains unrelated local changes, CMake
stops with an explicit error instead of silently building a different source.
