# Oronix UsbBridge (`oronix-usbbridge`) — Contributor & AI Agent Guide

`oronix-usbbridge` (`today.honkai.oronix.usbbridge`, `minSdk=29`, `targetSdk=35`, `v1.0.0` / `versionCode 1`) is the standalone, zero-network, zero-permission Android USB Host companion APK and portable pure-C11 Linux CLI suite (`cli/oronix-usb.c`, `cli/oronix-usb-serial.c`, `cli/vtty_daemon.c`, `cli/oronix-usb-flash.c`) for [Oronix (`Era-Nova/oronix`)](https://github.com/Era-Nova/oronix). It bridges non-rooted Android `UsbManager` device enumeration, OS permission prompts, and real kernel `usbfs` file descriptors into Oronix's Linux container over the frozen **Binder IPC v1** (`PROTOCOL_VERSION = 1`), **`VUSB_CTL_MAGIC` (`"USB1"`)**, and **`VTTY_MAGIC` (`"TTY1"`)** wire contracts.

---

## 1. Non-Negotiable Architectural & Security Redlines

All 5 static gates in `./tools/check-arch.sh` and all 7 binary gates in `tools/verify-apk.py` **must always pass**:

1. **Zero Gradle, zero Android NDK, zero AndroidX, pure Java 11 (APK) + portable C11 (CLI)**:
   - Companion APK is built strictly with `Makefile` + `aapt2` + `javac --release 11 -Xlint:deprecation` + `R8` (`d8.jar`) / `d8` + `zipalign` + `apksigner`.
   - Zero `androidx.*`, zero `android.app.AlertDialog`, zero `android.widget.Spinner` anywhere in the repo.
   - Zero wildcard internal imports (`import today.honkai.oronix...*;`). Every file's `package` must match its directory path.
2. **Zero Android permissions & zero native `.so` libraries in APK**:
   - `AndroidManifest.xml` must declare **0** `<uses-permission>`, `<uses-permission-sdk-23>`, or `<permission*>` entries (especially **zero `INTERNET`**).
   - Declares only `<uses-feature android:name="android.hardware.usb.host" android:required="false" />`.
   - Built APK must contain **0** `lib/` or `*.so` entries and **0** `NATIVE` DEX methods.
   - Built APK bundles the static `aarch64-linux-musl` multi-call CLI asset at `assets/bin/arm64-v8a/oronix-usb-tools` (DEFLATE, valid ELF64 LE `EM_AARCH64`, **0 `PT_INTERP`**, **0 `DT_NEEDED`**; companion APK itself never executes it, and APK size ceiling has been removed).
3. **Manifest hardening & non-intrusive opt-in attach handler**:
   - `package="today.honkai.oronix.usbbridge"`, `minSdkVersion="29"`, `targetSdkVersion="35"`, `android:versionCode >= 1`, `android:allowBackup="false"`, `android:fullBackupContent="false"`, `android:extractNativeLibs="false"`, `android:usesCleartextTraffic="false"`.
   - `<queries>` must only contain `<package android:name="today.honkai.oronix" />`.
   - `<meta-data android:name="today.honkai.oronix.usbbridge.PROTOCOL_VERSION" android:value="1" />`.
   - `UsbBridgeAttachActivity` must permanently default to **`android:enabled="false"`**, `android:excludeFromRecents="true"`, and `android:noHistory="true"` in `AndroidManifest.xml` so installing the companion never hijacks USB plug-in dialogs unless the user explicitly enables it locally in `UsbBridgeSetupActivity`.
4. **Pure-JVM zero-Android boundary**:
   - `java/today/honkai/oronix/usb/UsbBridgeLogic.java` and `test/today/honkai/oronix/usb/UsbBridgeLogicTest.java` must contain **0** `android.*` references and **0** JUnit dependencies.
   - `make test` runs directly on host JDK 11+ without `android.jar`.
5. **Runtime security, FD ownership & concurrency invariants**:
   - **Pre-Parcel caller auth**: `ServiceStub.onTransact()` and `CallbackStub.onTransact()` must verify `Binder.getCallingUid()` via `CompanionPackageVerifier` (multi-user safe `appId`, exclusive single-package UID, `checkSignatures()`, single-signer rejection of `hasMultipleSigners()`, constant-time SHA-256) **before reading any Parcel byte**.
   - **Companion-owned policy ceiling**: `UsbBridgeHub` persists `policy` privately in `usbbridge_prefs` (default `POLICY_ASK = 1`; options `POLICY_OFF = 0`, `POLICY_ASK = 1`, `POLICY_ALLOW_ATTACH = 2`). Can only be changed locally in `UsbBridgeSetupActivity`. When `POLICY_OFF`, every Binder request (`TX_LIST_DEVICES`, `TX_REQUEST_PERMISSION`, `TX_OPEN_DEVICE`) fails closed.
   - **API 29+ `getSerialNumber()` guard**: Never invoke `UsbDevice.getSerialNumber()` when unauthorized; always wrap in `SecurityException` handling.
   - **Zero FD leaks across Binder**: On `TX_OPEN_DEVICE`, `UsbBridgeHub` opens `UsbDeviceConnection`, duplicates via `ParcelFileDescriptor.fromFd(conn.getFileDescriptor())`, closes `conn` immediately in `finally`, and writes `pfd` with `Parcelable.PARCELABLE_WRITE_RETURN_VALUE` plus unconditional idempotent `closeQuietly(pfd)` in `finally`.
   - **Strict leaf mutex**: `UsbBridgeHub.lock` must **never** be held across Binder IPC (`linkToDeath`, `unlinkToDeath`, `isBinderAlive`, `FLAG_ONEWAY` callbacks), `UsbManager` calls, `PackageManager` calls, `BroadcastReceiver` registration, or `SharedPreferences` I/O.
6. **Secrets hygiene**:
   - **Never** read, print, log, or commit `keystore.properties`, `*.jks`, or `~/.config/nix-config/secrets/`.
7. **Changelog & Release workflow**:
   - Keep `CHANGELOG.md` entries in a strict 2-level bullet structure (`- Top-level summary` + indented `  - Details`); `.github/workflows/release.yml` extracts top-level bullets for release notes.
   - Pre-releases use SemVer RC tags `vX.Y.Z-rcN` (`--prerelease`, attaching `release-manifest.json` without touching `release-meta`); formal `vX.Y.Z` releases publish signed release & debug APKs + `release-manifest.json`, automatically update the single-commit orphan `release-meta` branch (with anti-downgrade guard & masked `GITHUB_TOKEN` env auth) for `Oronix >= 0.5.10`, and print a legacy `"usbbridge"` snippet for `updates-v1.json`.

---

## 2. Repository Layout

```text
oronix-usbbridge/
├── AndroidManifest.xml                           # Zero-permission manifest, PROTOCOL_VERSION=1, AttachActivity disabled by default
├── proguard-rules.pro                            # R8 shrinking rules (Manifest components kept via aapt-rules.pro)
├── Makefile                                      # check-arch / check-sync / test / test-cli / apk / verify-apk / clean
├── assets/icon.svg                               # Oronix UsbBridge branding icon
├── res/                                          # Bilingual EN / zh-CN strings, DayNight + Translucent themes, usb_device_filter.xml
├── java/today/honkai/oronix/
│   ├── core/
│   │   └── CompanionPackageVerifier.java         # [Vendored contract] Exclusive-UID + single-signer SHA-256 verifier
│   ├── usb/
│   │   ├── UsbBridgeLogic.java                   # [Vendored contract] Pure-JVM constants, descriptor parser, sysfs/udev/CLI formatters
│   │   ├── UsbBridgeProtocol.java                # [Vendored contract] Frozen Binder IPC v1 Stub/Proxy + zero-leak FD handoff
│   │   └── UsbBridgeVerifier.java                # [Vendored contract] Thin wrapper over CompanionPackageVerifier
│   └── usbbridge/
│       ├── UsbBridgeHub.java                     # [Companion] Leaf-mutex hub, policy ceiling, descriptor cache, UsbManager bridge
│       ├── UsbBridgeIpcService.java              # [Companion] Bound IUsbBridgeService peer-verified service
│       ├── UsbBridgeSetupActivity.java           # [Companion] Zero-AndroidX DayNight setup, policy & live device authorization UI
│       └── UsbBridgeAttachActivity.java          # [Companion] Translucent opt-in USB_DEVICE_ATTACHED trampoline (enabled=false)
├── cli/
│   ├── jx_vusb_proto.h                           # Frozen VUSB_CTL_MAGIC ("USB1") v1 SOCK_SEQPACKET + live uevent wire header
│   ├── jx_vtty_proto.h                           # Frozen VTTY_MAGIC ("TTY1") v1 virtual serial data/ctl wire header
│   ├── usb_serial_internal.h                     # Shared internal 5-chipset protocol, descriptor & vtty-daemon header
│   ├── oronix-usb.c                              # Portable termux-usb-compatible Linux CLI (-l/-v/--json/-r/-e/--status)
│   ├── oronix-usb-serial.c                       # Pure-C11 USB-to-Serial bridge (CDC-ACM/CH340/CH343/CP210x/FTDI/PL2303, RFC2217/PTY)
│   ├── vtty_daemon.c                             # Single-threaded async URB --vtty-daemon engine (real-deadline poll, dev-view snapshot, .lock + inode guard)
│   ├── oronix-usb-flash.c                        # Pure-C11 USB Mass Storage SCSI/BOT inspector, reader & verified image flasher
│   ├── oronix_usb_tools_main.c                   # Multi-call dispatcher for static aarch64-musl oronix-usb-tools asset
│   ├── test_oronix_usb.c                         # Host C test suite with live SOCK_SEQPACKET + SCM_RIGHTS mock server (142 assertions)
│   ├── test_oronix_usb_serial.c                  # Host C test suite for 5 serial chipsets, RFC 2217 & PTY relay (217 assertions)
│   ├── test_oronix_usb_flash.c                   # Host C test suite for SCSI/BOT CBW/CSW, LBA guards & mock block E2E (91 assertions)
│   ├── test_vtty_daemon.c                        # Host C test suite for multi-call dispatch, --vtty-daemon E2E, dev-view, idle sleep & lock safety
│   └── Makefile                                  # Standalone & multi-call C11 build & test rules (-Wall -Wextra -Werror)
├── test/today/honkai/oronix/usb/
│   └── UsbBridgeLogicTest.java                   # Standalone pure-JVM unit tests (zero android.*, zero JUnit)
├── tools/
│   ├── check-arch.sh                             # 5-point static architecture, manifest & header hygiene gate
│   ├── sign-apk.sh                               # Signing chain (env -> ./keystore.properties -> ../../wmdroid -> debug)
│   ├── verify-apk.py                             # Pure-Python 7-point binary / DEX / opt-in / signer gate
│   ├── gen-release-manifest.py                   # Schema v1 release-meta manifest generator & anti-downgrade guard
│   ├── test_gen_release_manifest.py              # Offline unit tests for release-manifest.json generation
│   └── check-contract-sync.sh                    # Byte-level diff check of 4 vendored Java contracts + jx_vusb_proto.h & jx_vtty_proto.h vs wmdroid
├── .github/
│   ├── actions/setup-android/action.yml          # Composite JDK 21 + Android SDK (no NDK) setup
│   └── workflows/{ci.yml,release.yml}            # CI + tagged RC/stable release w/ release-meta auto-publish
└── docs/                                         # Bilingual security/protocol & building guides (EN + zh-CN)
```

---

## 3. Frozen Contract Sync Workflow

The 4 vendored Java contract files (`CompanionPackageVerifier.java`, `UsbBridgeLogic.java`, `UsbBridgeProtocol.java`, `UsbBridgeVerifier.java`) are synced byte-for-byte with `wmdroid/app/java/today/honkai/oronix/{core,usb}/`, and `cli/jx_vusb_proto.h` + `cli/jx_vtty_proto.h` match `wmdroid/janux/include/{jx_vusb_proto.h,jx_vtty_proto.h}`.

- Verify byte-for-byte parity (4 Java contracts + 2 C protocol headers) against a `wmdroid` checkout via `make check-sync WMDROID_DIR=../../wmdroid`.
- Never alter frozen Binder descriptors, transaction codes, `VUSB_CTL_MAGIC`, struct field layouts, or `PROTOCOL_VERSION = 1` semantics without a coordinated v2 protocol bump across both repos.

---

## 4. Common Commands

```bash
./tools/check-arch.sh                 # 5-point static architecture & manifest hygiene gate
make test                             # Pure-JVM UsbBridgeLogicTest (no android.jar)
make test-cli                         # Host C11 CLI build + all 4 test suites (-Werror)
python3 -m unittest tools/test_gen_release_manifest.py -v  # Release manifest generator & anti-downgrade tests
make usb-tools-asset                  # Build static aarch64-linux-musl oronix-usb-tools (auto-detects MUSL_CC; native musl-gcc uses -static -no-pie)
make apk                              # Release APK (R8 shrunk + static aarch64-musl oronix-usb-tools asset) + 7-point binary & signer gate
make apk PREBUILT_USB_TOOLS_ASSET=... # Reuse prebuilt static arm64 oronix-usb-tools asset without local MUSL_CC
make apk BUILD_TYPE=debug             # Debug APK (d8 --debug, unshrunk)
make apk ORONIX_MAIN_APK=""           # Build without sibling wmdroid/build/oronix.apk signer comparison
make verify-apk                       # Re-run 7-point binary gate on existing build/oronix-usbbridge.apk
make check-sync WMDROID_DIR=...       # Verify 4 Java contracts + 2 C headers match wmdroid byte-for-byte
make clean                            # Remove build/ and cli/ build artifacts
```
