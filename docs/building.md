[← README](../README.md) | English | [简体中文](zh-CN/building.md)

# Building from Source & Testing

Oronix UsbBridge builds its `~45 KB` release APK (`today.honkai.oronix.usbbridge`, pure Java 11, zero native `.so`, zero AndroidX) and portable C11 Linux CLIs (`cli/oronix-usb`, `cli/oronix-usb-serial`, `cli/oronix-usb-flash`) **without Gradle and without Android NDK** using a single [`Makefile`](../Makefile).

---

## Prerequisites

| Target Scope | Required Tools |
| :--- | :--- |
| **Static architecture gate & pure-JVM tests** (`make check-arch`, `make test`) | **JDK 11+** (`javac`, `java`), `bash`, `awk`, `python3`, `make` — **no Android SDK or NDK required** |
| **Portable Linux CLIs build & tests** (`make cli`, `make test-cli`) | C11 compiler (`cc` / `gcc` / `clang`), Linux UAPI headers (`<linux/usbdevice_fs.h>`), and POSIX threads (`-pthread`) |
| **Android APK build & 7-point binary gate** (`make apk`, `make verify-apk`) | **JDK 21** (or JDK 11+, compiled with `--release 11`), **Android SDK** (`build-tools`: `aapt2`, `d8`, `d8.jar` for R8, `dexdump`, `zipalign`, `apksigner`; `platforms/android-*/android.jar`), and `python3` |
| **Vendored contract sync check** (`make check-sync`) | Checkout of `Era-Nova/oronix` (`../../wmdroid`, or override `WMDROID_DIR`) |

---

## Local Build & Testing Commands

```bash
# 1. Run 5-point static architecture & manifest hygiene gate
./tools/check-arch.sh

# 2. Run standalone pure-JVM UsbBridgeLogicTest (zero android.*, zero JUnit)
make test

# 3. Build & test all 3 portable C11 Linux CLIs (oronix-usb, oronix-usb-serial, oronix-usb-flash)
make test-cli

# 4. Build, R8-shrink, sign & verify release APK (~45 KB -> build/oronix-usbbridge.apk)
make apk

# 4b. Build release APK without sibling main APK signer comparison
make apk ORONIX_MAIN_APK=""

# 4c. Build debug APK (d8 --debug, unshrunk)
make apk BUILD_TYPE=debug

# 5. Re-run 7-point binary gate on existing APK
make verify-apk

# 6. Verify 4 vendored Java contracts + jx_vusb_proto.h match wmdroid byte-for-byte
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
5. `res/xml/usb_device_filter.xml` and `cli/jx_vusb_proto.h` protocol symbol checks.

### 7-Point Binary Gate (`tools/verify-apk.py`)
1. Zero `<uses-permission>` / `<permission*>` + `android.hardware.usb.host` `required=false`.
2. `UsbBridgeAttachActivity` disabled by default (`enabled=false`) and bound to compiled `res/xml/usb_device_filter.xml`.
3. Zero `lib/` or `*.so` entries, `>= 1` `classes*.dex`, `0` `NATIVE` DEX methods.
4. Manifest & DEX contracts (all 3 exported components + `<init>()V`, `PROTOCOL_VERSION == 1`, frozen Binder descriptors `IUsbBridgeService` & `IUsbBridgeCallback`).
5. DEX purity (`0` `Landroidx/`, `AlertDialog`, `Spinner`, or unexpected `Ltoday/honkai/oronix/` refs).
6. APK size ceiling (`<= 102,400 B` for release).
7. Single-signer SHA-256 verification (and optional `--match-signer-apk` / `--expected-signer-sha256`).

---

## CI & Release Workflows

- [`.github/workflows/ci.yml`](../.github/workflows/ci.yml): runs `./tools/check-arch.sh`, `make test`, `make test-cli`, and builds/verifies both release and debug APKs.
- [`.github/workflows/release.yml`](../.github/workflows/release.yml): triggers on `v*` tags (`vX.Y.Z-rcN` as GitHub Pre-release, `vX.Y.Z` as Release), runs `tools/test_gen_release_manifest.py`, signs & verifies release + debug APKs + `.sha256`, attaches `release-manifest.json` (`tools/gen-release-manifest.py`), automatically publishes the single-commit orphan `release-meta` branch on stable tags (with anti-downgrade protection), extracts top-level `CHANGELOG.md` bullets, and prints the legacy `"usbbridge"` `updates-v1.json` fallback block in Actions Step Summary.
