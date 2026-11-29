# Generated Takion protobuf sources

These files are checked in so a clean checkout can build without `protoc` or
the nanopb Python generator.

| File | SHA256 |
|---|---|
| `takion.pb.c` | `626E0D79C637E0984D044F23FAE10F145EC3AFF56D9B08E13994B85D5FFB85C7` |
| `takion.pb.h` | `41E226F58D5942AF33E4C5BCB575851F00B1FCD6255E3A6C3BC2AA8B9931EFE8` |

Provenance:

- Proto: `vendor/chiaki-ng/lib/protobuf/takion.proto` at chiaki-ng base
  `43728af2e639fecb8a7af1cd68c29820a40de973`
- Proto SHA256: `9E6C5ABDAF270235D9C338CC2AA390D9DDAA46231378463086520A16FAB9EF51`
- Generator: nanopb `0.4.9.3` (as recorded in the generated file headers)
- Runtime nanopb in `vendor/chiaki-ng/third-party/nanopb`: `0.4.9.2`;
  `PB_PROTO_HEADER_VERSION` is `40` for both.

The files were previously generated into the gitignored `build/gen` directory,
which made a clean clone fail at configure time. CMake now reads them from this
directory. They contain no local paths.

To regenerate (from the repository root):

```powershell
Push-Location generated\takion
protoc -o takion.pb `
  ..\..\vendor\chiaki-ng\lib\protobuf\takion.proto `
  -I ..\..\vendor\chiaki-ng\lib\protobuf
python ..\..\vendor\chiaki-ng\third-party\nanopb\generator\nanopb_generator.py `
  takion.pb
Pop-Location
```

The vendored generator reports `0.4.9.2`; use nanopb `0.4.9.3` if byte-for-byte
reproduction of the checked-in files is required.
