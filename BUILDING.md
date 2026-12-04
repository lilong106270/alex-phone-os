# Building Alex Phone OS

Alex Phone OS is a from-scratch phone operating system (ARM64 kernel,
system UI, app store, web browser) sharing its kernel/browser heritage
with Alex OS.

## Layout

- `arm64-p1/` — the main tree: kernel, UI, browser, built-in apps.
- `tools/` — packaging/publishing and host-side test scripts.
- `CHECKPOINT.md` / `PARALLEL-PLAN.md` — the running engineering log and
  step queue (in Chinese). `PROGRESS.md` is an auto-synced snapshot of
  the checkpoint tail; do not hand-edit.
- `PACKAGE-FORMAT.md` — the `.apkg` app package format.
- `research-*.md` — hardware carrier research (OnePlus 6 / PinePhone).

## Host requirements

Ubuntu 24.04. Run `./setup-toolchain.sh`, which installs:
gcc-aarch64-linux-gnu, qemu-system-arm, python3, python3-pil.

## Build

```sh
cd arm64-p1
./build.sh              # BOARD=virt (default): QEMU virt, output Image
BOARD=gauguin ./build.sh  # Redmi Note 9 Pro 5G (SM7225) variant
./run-qemu.sh           # boot the virt build under QEMU
./run-ui.sh             # boot with the full UI
```

### Generated blobs (UI build only)

The default build needs nothing else. The UI variant embeds two packed
blobs that are **generated, not stored in git**:

- `images.bin` — wallpaper/photos, produced by `tools/pack-images.py`
  (self-contained, procedurally generated sources).
- `tiles.bin` — packed OpenStreetMap tile blob, produced by
  `tools/pack-tiles.py`; it needs a local tile cache, so this step is
  optional and only affects the map app's offline tiles.

Regenerate them before a `BUILD_UI` build if you need the full UI image.

## Packages

Apps ship as `.apkg` packages (see `PACKAGE-FORMAT.md`), built with
`arm64-p1/gen-pkg.py`. The store signing key is not in this repository;
generate a local development key — never commit a private key.

## License

Apache-2.0 — see `LICENSE`. Map tile data, when regenerated, remains
© OpenStreetMap contributors (ODbL).
