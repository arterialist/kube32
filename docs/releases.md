# Releases

Each kube32 release `X.Y.Z` publishes prebuilt firmware, simulators, SDKs and a container image, so boards, the simulator and pods need no clone of the repository. Releases are listed on [GitHub](https://github.com/arterialist/kube32/releases), with notes from `CHANGELOG.md`.

## Assets

Firmware assets use `<id>` = `<chip>` (for default chip builds such as `esp32s3`, `esp32`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`, `esp32s2`) or `<chip>-<variant>` (for board variants such as `esp32s3-atoms3r-cam` or `esp32s31-coreboard`):

| Asset | Contents |
| --- | --- |
| `kube32-firmware-<id>-X.Y.Z.bin` | For a first install: one merged image written at `0x0` with the bootloader (at the chip's ROM offset), partition table (`0x8000`), empty `otadata` (when present), and the firmware in the first app slot. Fills gaps with `0xff` and erases NVS (`0x9000` to `0x10fff`). |
| `kube32-firmware-<id>-X.Y.Z-bootloader.bin`, `-partitions.bin`, `-otadata.bin`, `-app.bin` | The same parts one by one, for updates over USB that keep NVS: bootloader at the chip's ROM offset (`0x0`, `0x1000`, or `0x2000`), partition table at `0x8000`, empty `otadata` at `0x11000` (omitted if the partition table has no `otadata`), and app at `0x20000`. |
| `kube32-firmware-<id>-X.Y.Z-flash.json` | Per-target parts with offsets, sizes, and SHA-256 digests, plus `chip`, `chip_family`, `variant`, `maturity` (`verified`, `emulated`, `experimental`), `experimental` flag, `emulation`, `bootloader_offset`, and flash settings (`flash_mode`, `flash_freq`, `flash_size`). |
| `chips.json` | Metadata index of every packaged chip and variant in the release (`version`, `manifests` pointers to `verified`/`experimental`/`variants`, and per-target `chips[]` entries with maturity, boot offset, flash settings, SHA-256, and asset filenames). |
| `manifest.json` | ESP Web Tools manifest for **verified** default chip builds (`ESP32-S3`), used by the primary [browser installer](flash.md) button. |
| `manifest-experimental.json` | ESP Web Tools manifest for **emulated** and **experimental** default chip builds (`ESP32`, `ESP32-S2`, `ESP32-C3`, `ESP32-C5`, `ESP32-C6`, `ESP32-C61`, `ESP32-H2`, `ESP32-P4`), used by the opt-in experimental [browser installer](flash.md#experimental-emulated-chips) section. |
| `manifest-<id>.json` | Dedicated ESP Web Tools manifest for board variants that require distinct hardware settings (for example `manifest-esp32s3-atoms3r-cam.json`). |
| `kube32-sim-X.Y.Z-<platform>.tar.gz` | `kube32-sim` for `macos-arm64`, `macos-x86_64` (macOS 13 or later), `linux-x86_64` and `linux-arm64` (statically linked) |
| `kube32-c-sdk-X.Y.Z.tar.gz` | `include/runtime/k32_app_abi.h`, a Makefile and an example request pod |

Each image, archive, `-flash.json`, and `chips.json` has a `.sha256` file next to it, in the format `sha256sum -c` reads. The firmware reports `X.Y.Z` as its version in `GET /version` (`kube32Version`, alongside `"maturity"`), `K32_CMD:FIRMWARE` and the node's `osImage`.

The `-app.bin` image is also what [firmware rollouts](firmware-updates.md) install over the network (`kube32 firmware push`) on dual-slot chips. With `esptool`, a first install writes the merged image at `0x0`, and an update writes the parts at the offsets listed in `-flash.json` (for example `0x0` bootloader on `esp32s3`, `0x1000` on `esp32`/`esp32s2`, `0x2000` on `esp32s31`/`esp32c5`/`esp32p4`):

```sh
# First install (ESP32-S3 verified): erases the stored settings
esptool --chip esp32s3 --port <serial-port> --baud 921600 write-flash 0x0 kube32-firmware-esp32s3-X.Y.Z.bin

# Update (ESP32-S3 verified): keeps NVS
esptool --chip esp32s3 --port <serial-port> --baud 921600 write-flash \
    0x0 kube32-firmware-esp32s3-X.Y.Z-bootloader.bin 0x8000 kube32-firmware-esp32s3-X.Y.Z-partitions.bin \
    0x11000 kube32-firmware-esp32s3-X.Y.Z-otadata.bin 0x20000 kube32-firmware-esp32s3-X.Y.Z-app.bin
```

Prefer `kube32 flash [--chip <target>] [--variant <name>] [--experimental]` so per-chip bootloader offsets, `esptool` version checks, and SHA-256 verification are handled automatically.

## Container image

`ghcr.io/arterialist/kube32-sim` runs the simulator on `linux/amd64` and `linux/arm64`, tagged `X.Y.Z` and `latest`. It starts a control plane and one worker with the API server on port 6443, the Ingress controller on port 8080 and the pod HTTP server on port 17000:

```sh
docker run --rm -p 6443:6443 -p 8080:8080 ghcr.io/arterialist/kube32-sim
```

In a second terminal:

```sh
kubectl config set-cluster kube32-sim --server=http://127.0.0.1:6443
kubectl config set-context kube32-sim --cluster=kube32-sim
kubectl config use-context kube32-sim
kubectl get nodes
kubectl apply -f https://raw.githubusercontent.com/arterialist/kube32/main/examples/echo.yaml
curl http://127.0.0.1:8080/echo
```

Arguments after the image name replace the default `--ingress-port 8080 --pod-port 17000`; `--help` lists them all.

## SDKs

The Rust SDK is the [`kube32-sdk`](https://crates.io/crates/kube32-sdk) crate, versioned with the release:

```sh
cargo add kube32-sdk
```

The C SDK archive builds its example with `make` (clang with the `wasm32` target and `wasm-ld` or `rust-lld`). [Writing pods](app-development.md) covers both.

## Cutting a release

1. Move the `[Unreleased]` entries of `CHANGELOG.md` under a heading `## [X.Y.Z] - YYYY-MM-DD` and merge that to `main`.
2. Tag the commit and push the tag:

    ```sh
    git tag -a vX.Y.Z -m "kube32 X.Y.Z"
    git push origin vX.Y.Z
    ```

The tag starts `.github/workflows/release.yml`:

| Job | Work |
| --- | --- |
| Version and release notes | Takes `X.Y.Z` from the tag and the notes from the `CHANGELOG.md` section, and fails when the section is missing |
| Firmware | Builds the verified `esp32s3` release (`pio run -e esp32s3`) plus multi-chip experimental/emulated targets and variants (`atoms3r-cam`, `esp32`, `esp32s2`, `esp32c3`, `esp32c5`, `esp32c6`, `esp32c61`, `esp32h2`, `esp32p4`) with `KUBE32_VERSION=X.Y.Z`, then runs `scripts/release/package-firmware.py` (and `--assemble`) to emit per-target merged images, parts, `-flash.json`, `chips.json`, `manifest.json`, `manifest-experimental.json`, `manifest-<variant>.json`, and `.sha256` checksums |
| Simulator | `kube32-sim` for each platform: macOS builds against a static OpenSSL (`scripts/release/build-openssl-macos.sh`), Linux builds are the Dockerfile's static musl build on native runners. Each binary starts and serves the API as `X.Y.Z` (`scripts/release/smoke-sim.sh`) |
| C SDK | `scripts/release/package-c-sdk.sh`, then builds the example from the archive |
| Container image | Puts the Linux binaries into the image for both platforms, checks it, and pushes `X.Y.Z` and `latest` |
| Rust crate | Sets the crate version to `X.Y.Z` and runs `cargo publish` |
| Python package | `.github/workflows/publish-python.yml` builds the wheel/sdist of `kube32` and publishes to PyPI via OIDC trusted publishing when the GitHub release is published |
| GitHub Release | Checks every checksum, creates release `vX.Y.Z` with the assets, and starts the docs workflow, which copies `manifest.json`, `manifest-experimental.json`, any variant manifests, `chips.json`, and their referenced merged images to the site for the browser installer |

Nothing is published until the firmware, simulator and C SDK jobs succeed. A tag with a suffix, such as `v0.5.0-rc.1`, makes a prerelease: no `latest` image tag, and the browser installer keeps the previous release.

Run the workflow by hand from the Actions tab to rehearse a release. With **dry-run** on (the default), it builds everything as version `0.0.0-dev` (or the version given) and keeps the assets as the workflow artifact `release-dry-run`. Run on a tag with **dry-run** off, it publishes that tag's release again: it replaces the release's assets, and skips the crate when crates.io has that version.

### Verify publication

Check the GitHub Release, the versioned container image, the Rust crate and the [Python package](https://pypi.org/project/kube32/). Compare the version in the [verified browser installer manifest](https://arterialist.github.io/kube32/firmware/latest/manifest.json), the [experimental manifest](https://arterialist.github.io/kube32/firmware/latest/manifest-experimental.json), and [`chips.json`](https://arterialist.github.io/kube32/firmware/latest/chips.json) with the latest stable release.

If the release workflow created the GitHub Release but no Python workflow started, first check that the version is absent from PyPI and no publish job is running. Dispatch the Python workflow on the published stable tag with `gh workflow run publish-python.yml --ref vX.Y.Z`. The workflow checks the release and the wheel version before publishing.

### Repository settings

| Setting | Value |
| --- | --- |
| Settings, Actions, General, Workflow permissions | Read repository contents. The jobs ask for `contents: write`, `packages: write`, `actions: write` and `id-token: write` themselves. |
| Settings, Pages, Source | GitHub Actions |
| Secret `CARGO_REGISTRY_TOKEN` | A crates.io API token with the `publish-new` and `publish-update` scopes, for the first publish of `kube32-sdk` |
| crates.io trusted publishing | After the first publish: on crates.io, `kube32-sdk`, Settings, Trusted Publishing, add repository `arterialist/kube32` and workflow `release.yml`, then delete the secret. The crate job asks crates.io for a token when the secret is absent. |
| Package `kube32-sim` | After the first push, set the package's visibility to public under the repository's Packages, and keep "Inherit access from source repository" |
