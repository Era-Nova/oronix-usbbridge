[← README](../README.md) | English | [简体中文](zh-CN/building.md)

# Building from Source & Testing

Oronix UsbBridge builds its pure Java 11 companion APK (`today.honkai.oronix.usbbridge`, zero native `.so`, zero AndroidX, embedding the static `aarch64-linux-musl` multi-call asset `assets/bin/arm64-v8a/oronix-usb-tools`) and portable C11 Linux CLIs (`cli/oronix-usb`, `cli/oronix-usb-serial` + `cli/vtty_daemon.c`, `cli/oronix-usb-flash`, `cli/oronix-usb-tools`) **without Gradle and without Android NDK** using a single [`Makefile`](../Makefile).

---

## Prerequisites

| Target Scope | Required Tools |
| :--- | :--- |
| **Static architecture gate & pure-JVM tests** (`make check-arch`, `make test`) | **JDK 11+** (`javac`, `java`), `bash`, `awk`, `python3`, `make` — **no Android SDK or NDK required** |
| **Portable Linux CLIs build & tests** (`make cli`, `make test-cli`) | C11 compiler (`cc` / `gcc` / `clang`), Linux UAPI headers (`<linux/usbdevice_fs.h>`), and POSIX threads (`-pthread`) |
| **Static ARM64 multi-call asset** (`make usb-tools-asset`) | `aarch64-linux-musl-gcc` / `aarch64-unknown-linux-musl-gcc` / native ARM64 `musl-gcc` (`musl-tools`) / `zig cc -target aarch64-linux-musl` (override via `MUSL_CC=...`), **or** pass a prebuilt binary via `PREBUILT_USB_TOOLS_ASSET=...` |
| **Android APK build & 7-point binary gate** (`make apk`, `make verify-apk`) | **JDK 21** (or JDK 11+, compiled with `--release 11`), **Android SDK** (`build-tools`: `aapt2`, `d8`, `d8.jar` for R8, `dexdump`, `zipalign`, `apksigner`; `platforms/android-*/android.jar`), `python3`, and `MUSL_CC` (or `PREBUILT_USB_TOOLS_ASSET`) |
| **Vendored contract sync check** (`make check-sync`) | Checkout of `Era-Nova/oronix` (`../../wmdroid`, or override `WMDROID_DIR`) |

---

## Local Build & Testing Commands

```bash
# 1. Run 5-point static architecture & manifest hygiene gate
./tools/check-arch.sh

# 2. Run standalone pure-JVM UsbBridgeLogicTest (zero android.*, zero JUnit)
make test

# 3. Build & test all C11 Linux CLIs, multi-call oronix-usb-tools & --vtty-daemon (4 suites, -Werror)
make test-cli

# 3b. Build the static aarch64-linux-musl multi-call asset directly
make usb-tools-asset
# Or override compiler / use native ARM64 musl-gcc (automatically selects -static -no-pie):
# make usb-tools-asset MUSL_CC=musl-gcc

# 4. Build, R8-shrink, embed static arm64 asset, sign & verify release APK (~135 KB -> build/oronix-usbbridge.apk)
make apk

# 4b. Build release APK using a prebuilt static arm64 asset (no local MUSL_CC needed)
make apk PREBUILT_USB_TOOLS_ASSET=/path/to/oronix-usb-tools ORONIX_MAIN_APK=""

# 4c. Build debug APK (d8 --debug, unshrunk)
make apk BUILD_TYPE=debug

# 5. Re-run 7-point binary gate on existing APK
make verify-apk

# 6. Verify 4 vendored Java contracts + jx_vusb_proto.h + jx_vtty_proto.h match wmdroid byte-for-byte
make check-sync WMDROID_DIR=../../wmdroid

# 7. Clean build outputs
make clean
```

---

## Signing Chain & Keystore Setup

> [!IMPORTANT]
> **Same-certificate requirement**: `today.honkai.oronix` and `today.honkai.oronix.usbbridge` enforce mutual single-signer SHA-256 certificate equality on every Binder transaction. Both APKs **must be signed with the exact same sole key**. Never commit `keystore.properties` or `.jks` files.

[`tools/sign-apk.sh`](../tools/sign-apk.sh) resolves credentials in order:
1. Explicit environment / Make variables (`KEYSTORE` / `KEYSTORE_PROPERTIES`).
2. Local `./keystore.properties` *(gitignored)*.
3. Sibling `../../wmdroid/keystore.properties` or `../wmdroid/keystore.properties`.
4. Auto-generated `~/.android/debug.keystore`.

---

## Verification Gates

### 5-Point Static Gate (`tools/check-arch.sh`)
1. Package-directory consistency & zero wildcard internal imports.
2. Pure-JVM zero-Android & zero-JUnit boundary on `UsbBridgeLogic.java` and `test/**`.
3. Zero AndroidX, zero `AlertDialog`, zero `Spinner`.
4. Manifest hygiene: `package="today.honkai.oronix.usbbridge"`, `versionCode >= 1`, `minSdk=29`/`targetSdk=35`, **0** permissions, `android.hardware.usb.host` `required="false"`, `<queries>` only `today.honkai.oronix`, hardened `<application>`, `PROTOCOL_VERSION="1"`, and `UsbBridgeAttachActivity` defaulting to `enabled="false"`, `excludeFromRecents="true"`, `noHistory="true"`.
5. `res/xml/usb_device_filter.xml`, `cli/jx_vusb_proto.h`, and `cli/jx_vtty_proto.h` protocol symbol checks.

### 7-Point Binary Gate (`tools/verify-apk.py`)
1. Zero `<uses-permission>` / `<permission*>` + `android.hardware.usb.host` `required=false`.
2. `UsbBridgeAttachActivity` disabled by default (`enabled=false`) and bound to compiled `res/xml/usb_device_filter.xml`.
3. Zero `lib/` or `*.so` entries, `>= 1` `classes*.dex`, `0` `NATIVE` DEX methods.
4. Manifest & DEX contracts (all 3 exported components + `<init>()V`, `PROTOCOL_VERSION == 1`, frozen Binder descriptors `IUsbBridgeService` & `IUsbBridgeCallback`).
5. DEX purity (`0` `Landroidx/`, `AlertDialog`, `Spinner`, or unexpected `Ltoday/honkai/oronix/` refs).
6. Static companion CLI asset (`assets/bin/arm64-v8a/oronix-usb-tools`): DEFLATE-compressed, valid ELF64 little-endian `EM_AARCH64` (`183`), **0 `PT_INTERP`**, **0 `DT_NEEDED`** (APK size ceiling removed).
7. Single-signer SHA-256 verification (and optional `--match-signer-apk` / `--expected-signer-sha256`).

---

## CI & Release Workflows

- [`.github/workflows/ci.yml`](../.github/workflows/ci.yml): runs a native `ubuntu-24.04-arm` `build-usb-tools` job (`musl-tools`, `make test-cli`, `make usb-tools-asset`, `readelf` 0 `PT_INTERP`/0 `DT_NEEDED` check + native `--version` smoke test), then runs `build` on `ubuntu-latest` (`./tools/check-arch.sh`, `make test`, `make test-cli`, and release/debug APK builds consuming `PREBUILT_USB_TOOLS_ASSET`).
- [`.github/workflows/release.yml`](../.github/workflows/release.yml): triggers on `v*` tags (`vX.Y.Z-rcN` as GitHub Pre-release, `vX.Y.Z` as Release), builds & tests the static ARM64 asset in `build-usb-tools` (`ubuntu-24.04-arm`), runs `tools/test_gen_release_manifest.py` and APK builds with `PREBUILT_USB_TOOLS_ASSET`, signs & verifies release + debug APKs + `.sha256`, attaches `release-manifest.json` (`tools/gen-release-manifest.py`), automatically publishes the single-commit orphan `release-meta` branch on stable tags (with anti-downgrade protection), extracts top-level `CHANGELOG.md` bullets, and prints the legacy `"usbbridge"` `updates-v1.json` fallback block in Actions Step Summary.
