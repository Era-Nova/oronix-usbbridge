<p align="center"><img src="assets/icon.svg" width="88" height="88" alt="Oronix UsbBridge"></p>

<div align="center">

# Oronix UsbBridge

Zero-network, zero-permission Android USB Host companion APK and portable Linux CLI for [Oronix](https://github.com/Era-Nova/oronix) (`today.honkai.oronix`), exposing non-rooted Android USB-OTG peripherals and firmware-flashing devices (`esptool`, `openocd`, `dfu-util`, `fastboot`, `st-flash`, `avrdude`, `libusb`) to Linux containers.

English | [简体中文](README_zh.md) | [Releases](https://github.com/Era-Nova/oronix-usbbridge/releases) | [Docs](#documentation) | [Oronix Main App](https://github.com/Era-Nova/oronix)

`Android 10+ (API 29–35)` · `Pure Java 11 + Static ARM64 CLI Asset` · `0 Permissions / 0 Native .so` · `IPC v1 / VUSB / VTTY` · `GPL-3.0 / Commercial`

</div>

---

## Why a Separate Companion APK?

On non-rooted Android devices, direct Linux `open("/dev/bus/usb/BBB/DDD")` fails with `EACCES` because SELinux and DAC restrict `usbfs` nodes to `system_server`. Only an Android app calling `UsbManager.requestPermission()` + `UsbManager.openDevice()` can obtain a real kernel `struct usb_dev_state` file descriptor from Android.

Oronix isolates this USB Host bridge into a dedicated companion APK (`today.honkai.oronix.usbbridge`) rather than coupling it into the main app (`today.honkai.oronix`) for three reasons:

1. **Strict Linux kernel UID isolation**: Oronix executes guest Linux workloads (including `--no-sandbox` browsers and Electron apps) under `today.honkai.oronix`'s UID. Keeping `UsbManager` access, local policy ceiling, and USB permission grants behind a separate zero-permission kernel UID enforces defense in depth.
2. **Zero impact on users who don't use USB-OTG**: Users who never connect USB debuggers or microcontrollers never have USB Host receivers or attach handlers installed, and Oronix incurs zero wake/bind overhead when USB Bridge is disabled.
3. **Zero USB plug-in hijacking**: Even when installed, `UsbBridgeAttachActivity` defaults to `android:enabled="false"` in `AndroidManifest.xml`, so UsbBridge never pops up on USB plug-in unless you explicitly enable the opt-in handler.

---

## Security & Isolation Guarantees

| Guarantee | Mechanism |
| :--- | :--- |
| **Zero Android Permissions** | Declares **0** `<uses-permission>` / `<permission*>` entries (no `INTERNET`, no storage, no location). Only declares `<uses-feature android:name="android.hardware.usb.host" android:required="false" />`. Enforced statically (`tools/check-arch.sh`) and on built APKs (`tools/verify-apk.py`). |
| **Mutual Single-Signer Verification** | Every Binder transaction on both `IUsbBridgeService` and `IUsbBridgeCallback` verifies `Binder.getCallingUid()`, exclusive single-package UID ownership (`today.honkai.oronix` ↔ `today.honkai.oronix.usbbridge`), single-signer certificate (rejecting multi-signer APKs), and constant-time SHA-256 equality **before reading any Parcel byte**. |
| **Companion-Owned Policy Ceiling** | UsbBridge persists its own local policy (`Off` / `Ask on demand` *(default)* / `Allow auto-prompt`) in private `usbbridge_prefs`. Oronix cannot escalate policy over IPC; when set to `Off`, every Binder call fails closed. |
| **Non-Intrusive Opt-in Attach Handler** | `UsbBridgeAttachActivity` is `android:enabled="false"` by default and can only be toggled locally via `PackageManager.setComponentEnabledSetting`. |
| **Zero Retained USB FDs** | On `TX_OPEN_DEVICE`, UsbBridge duplicates `UsbDeviceConnection`'s kernel FD via `ParcelFileDescriptor.fromFd()`, closes `UsbDeviceConnection` immediately in `finally`, and transfers ownership via `PARCELABLE_WRITE_RETURN_VALUE` with guaranteed close on exception. |
| **Strict Leaf Mutex & API 29+ Guards** | `UsbBridgeHub.lock` is never held across Binder IPC, `UsbManager`, or `PackageManager` calls. `UsbDevice.getSerialNumber()` is never called without permission and always guarded against `SecurityException`. |
| **Auditable Pure Java + Verified Static CLI Asset** | Release APK (`~135 KB`, R8-shrunk, Gradle-free, NDK-free) contains **0** native `.so` libraries, **0** `NATIVE` DEX methods, and **0** AndroidX dependencies, with hardened Manifest (`allowBackup="false"`, `fullBackupContent="false"`, `extractNativeLibs="false"`, `usesCleartextTraffic="false"`). Bundles the static `aarch64-linux-musl` multi-call binary at `assets/bin/arm64-v8a/oronix-usb-tools` (verified by Gate 6 for `ELF64 LE EM_AARCH64`, `0 PT_INTERP`, `0 DT_NEEDED`; never executed by the companion APK itself). |

[Full Security Architecture & Frozen Protocol Reference →](docs/security-and-protocol.md)

---

## Companion Policies

| Policy | Behavior |
| :--- | :--- |
| **Off (`off`)** | Fails closed on all host IPC calls (`TX_LIST_DEVICES` returns empty, `TX_REQUEST_PERMISSION` denies, `TX_OPEN_DEVICE` returns `OPEN_ERR_DISABLED`). |
| **Ask on demand (`ask`)** *(Default)* | Oronix may list attached USB devices, request Android USB permission on demand, and open already-authorized devices. No automatic plug-in prompts. |
| **Allow auto-prompt (`allow_attach`)** | Automatically triggers Android's system USB permission dialog when a USB device attaches while keeping full OS consent enforcement. |

---

## Linux CLI Tools (`cli/` & `oronix-usb-tools`)

This repository ships a portable, zero-dependency pure-C11 Linux CLI suite under [`cli/`](cli/), available both as standalone binaries and as the static `aarch64-linux-musl` multi-call binary `oronix-usb-tools` (`cli/oronix_usb_tools_main.c`, bundled in the companion APK at `assets/bin/arm64-v8a/oronix-usb-tools`):

### 1. `oronix-usb` — Control & FD Handoff (`cli/oronix-usb.c`)

Implements the frozen `VUSB_CTL_MAGIC` (`"USB1"`) `SOCK_SEQPACKET` + `SCM_RIGHTS` protocol over `/run/user/0/usb.sock` (compatible with `termux-usb` workflows):

```bash
oronix-usb -l                              # List attached /dev/bus/usb/BBB/DDD paths
oronix-usb -l -v                           # Verbose table (DEVICE, VID:PID, PERM, CLASS, PRODUCT)
oronix-usb -l --json                       # Machine-readable JSON array
oronix-usb --status                        # Print UsbBridge companion status
oronix-usb -r /dev/bus/usb/001/002         # Request Android USB permission (also accepts 1:2)
oronix-usb -e my-flasher --opt /dev/bus/usb/001/002
                                           # Open real kernel USB FD via SCM_RIGHTS, clear FD_CLOEXEC,
                                           # export ORONIX_USB_FD=<fd>, and exec my-flasher --opt <fd>
```

### 2. `oronix-usb-serial` — Userspace USB-to-Serial Bridge & Virtual TTY Daemon (`cli/oronix-usb-serial.c`, `cli/vtty_daemon.c`)

Pure-C11 Linux `usbfs` userspace serial driver supporting **CDC-ACM** (ESP32-S3/C3/C6, RP2040, Arduino Uno R4/Leonardo, STM32 VCP, WCH CH343 `1a86:55d3` / CH9102 `1a86:55d4` CDC-first with CH340 fallback), **WCH CH340/CH341**, **Silicon Labs CP210x**, **FTDI FT232R/H/2232/4232/FT-X** (with 2-byte status header stripping), and **Prolific PL2303/PL2303G**. Works directly on `/dev/bus/usb/BBB/DDD` (via `janux` `vusb`), via `--fd <N>` / `$ORONIX_USB_FD`, or as a single-threaded async-URB `--vtty-daemon` (`cli/vtty_daemon.c`, `VTTY_MAGIC` `"TTY1"` v1) exposing virtual `/dev/ttyACM*` / `/dev/ttyUSB*` ports to Linux containers:

```bash
# RFC 2217 TCP bridge (binds 127.0.0.1 by default; supports baud switching & DTR/RTS auto-reset)
oronix-usb-serial --rfc2217 4000 /dev/bus/usb/001/002
esptool.py --port rfc2217://127.0.0.1:4000 --baud 921600 chip_id

# Linux PTY bridge with stable symlink (for minicom, screen, picocom, pyserial)
oronix-usb-serial --pty /tmp/ttyUSB0 --baud 115200 /dev/bus/usb/001/002

# Single-threaded virtual TTY daemon (exposes /dev/ttyACM* / /dev/ttyUSB* via janux vtty)
oronix-usb-serial --vtty-daemon /run/oronix/vtty

# Or launch via oronix-usb -e (inherits kernel FD via $ORONIX_USB_FD)
oronix-usb -e oronix-usb-serial --rfc2217 4000 /dev/bus/usb/001/002
```

### 3. `oronix-usb-flash` — Mass Storage SCSI/BOT Inspector & Image Flasher (`cli/oronix-usb-flash.c`)

Safety-first pure-C11 USB Mass Storage Bulk-Only Transport (`class=0x08, subclass=0x06, protocol=0x50`) tool supporting `INQUIRY`, `READ CAPACITY (10)/(16)`, bounded 64 KiB `READ/WRITE (10)/(16)`, `SYNCHRONIZE CACHE (10)`, and full byte-for-byte `--verify`:

```bash
# Inspect device (default read-only mode; reattaches kernel driver on clean exit)
oronix-usb-flash --info /dev/bus/usb/001/003

# Dump raw sectors safely
oronix-usb-flash --read /dev/bus/usb/001/003 --offset-blocks 0 --count-blocks 2048 --out backup.img

# Flash a raw disk image (strictly requires --yes-overwrite-device) with readback verification
oronix-usb-flash --write /dev/bus/usb/001/003 --in linux.img --yes-overwrite-device --verify
```

---

## Quick Start

Requires **Android 10+** (`API 29+`), Android USB Host (OTG) hardware support, and **[Oronix](https://github.com/Era-Nova/oronix)** (`today.honkai.oronix`) signed with the **same signing certificate**.

1. Install matching-signature `oronix-usbbridge-v*.apk` from [GitHub Releases](https://github.com/Era-Nova/oronix-usbbridge/releases) (or build locally with the same keystore).
2. Connect a USB-OTG peripheral (e.g. CH340/CP2102/FTDI serial adapter, ST-Link, J-Link, RP2040/ESP32, STM32 DFU, Android fastboot device).
3. Launch **Oronix UsbBridge** to verify Oronix signature parity, keep or adjust the local access policy, and tap **Authorize** on any connected USB device (or enable USB Bridge inside **Oronix → Settings → USB Devices** to request access on demand from Linux).

---

## Documentation

| Guide | Covers |
| :--- | :--- |
| [Security & Frozen Protocols](docs/security-and-protocol.md) | UID isolation, single-signer verification, policy ceiling, Binder IPC v1, `VUSB_CTL_MAGIC` (`"USB1"`), and `VTTY_MAGIC` (`"TTY1"`) wire specs |
| [Building from Source](docs/building.md) | Gradle-free / NDK-free APK build, C11 CLI build/test, signing chain, 5 static & 7 binary gates, CI/Release |
| [Contributor & AI Agent Guide](AGENTS.md) | Non-negotiable architectural redlines, repo layout, and contract sync workflow |
| [Contributing](CONTRIBUTING.md) | Dual-licensing grant (`GPL-3.0-only` + commercial) and PR pre-flight checks |
| [Changelog](CHANGELOG.md) | Standalone release history and notable changes |

**Ecosystem repos**: [`Era-Nova/oronix`](https://github.com/Era-Nova/oronix) (Oronix main app) · [`Era-Nova/oronix-keyboard`](https://github.com/Era-Nova/oronix-keyboard) (KeyBridge companion) · [`Era-Nova/oronix-packages`](https://github.com/Era-Nova/oronix-packages) (Nix bases, drivers & `updates-v1.json`)

---

## Building from Source

Requires **JDK 11+** (JDK 21 recommended), **Android SDK** (`build-tools` + `android.jar`) and an `aarch64-linux-musl` C compiler (`MUSL_CC`, or `PREBUILT_USB_TOOLS_ASSET`) for the APK, and a standard C11 compiler (`cc`) for host Linux CLI builds/tests — **no Gradle and no Android NDK**.

```bash
./tools/check-arch.sh          # 5-point static architecture & manifest hygiene gate
make test                      # Standalone pure-JVM UsbBridgeLogicTest
make test-cli                  # Build & test C11 CLIs, multi-call binary & --vtty-daemon (4 suites)
make usb-tools-asset           # Build static aarch64-linux-musl multi-call asset
make apk                       # Build, R8-shrink, embed asset, sign & run 7-point gate -> build/oronix-usbbridge.apk
make apk BUILD_TYPE=debug      # Build debug APK (d8 --debug, unshrunk)
make check-sync                # Verify 4 Java contracts + jx_vusb_proto.h & jx_vtty_proto.h match ../../wmdroid
```

[Full build, signing & verification guide →](docs/building.md)

---

## License

Oronix UsbBridge is dual-licensed under **GNU GPLv3 (`GPL-3.0-only`)** and a **Commercial License**:

- **Open-Source License (`GPL-3.0-only`)**: You are free to use, modify, and redistribute Oronix UsbBridge under the terms of the [GNU General Public License v3.0](LICENSE) (`GPL-3.0-only`). Any distribution or derivative work incorporating Oronix UsbBridge must also be licensed under `GPL-3.0-only` with full corresponding source code.
- **Commercial License**: If you want to embed, bundle, preinstall, or distribute Oronix UsbBridge inside closed-source / proprietary products, commercial apps, or OEM device firmware without complying with `GPL-3.0-only` source-disclosure obligations, you must obtain a commercial license. For commercial licensing inquiries, please contact the author via [GitHub (@qrzbing)](https://github.com/qrzbing) or [Era-Nova/oronix](https://github.com/Era-Nova/oronix).
- **Trademarks**: The **Oronix** and **Oronix UsbBridge** names, logo, and branding are not granted under GPL-3.0. Modified builds or unofficial redistributions must not use the Oronix name or icon in a way that suggests official endorsement.

Contributions are welcome — please see [CONTRIBUTING.md](CONTRIBUTING.md) before submitting a pull request.
