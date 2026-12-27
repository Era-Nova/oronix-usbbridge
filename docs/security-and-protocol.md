[← README](../README.md) | English | [简体中文](zh-CN/security-and-protocol.md)

# Security Architecture & Frozen Wire Protocols (v1)

Oronix UsbBridge (`today.honkai.oronix.usbbridge`) is engineered around **Linux kernel UID isolation**, **pre-Parcel mutual single-signer authentication**, **zero-leak USB file descriptor handoff**, and three frozen v1 wire contracts shared with [Oronix](https://github.com/Era-Nova/oronix) (`today.honkai.oronix`): Binder IPC v1, `VUSB_CTL_MAGIC` (`"USB1"`), and `VTTY_MAGIC` (`"TTY1"`).

---

## 1. Process Isolation & Manifest Hardening

```mermaid
flowchart LR
    subgraph Guest["Linux Container (janux)"]
        CLI["oronix-usb / libusb / esptool / openocd"]
    end

    subgraph Host["today.honkai.oronix (Linux UID A)"]
        Server["UsbServer (SOCK_SEQPACKET + SCM_RIGHTS)"]
        Client["UsbBridgeClient"]
        Server <--> Client
    end

    subgraph Companion["today.honkai.oronix.usbbridge (Linux UID B · 0 Permissions)"]
        IPC["UsbBridgeIpcService (ServiceStub)"]
        Hub["UsbBridgeHub (Leaf Mutex + Policy Ceiling + Cache)"]
        Setup["UsbBridgeSetupActivity (Local Policy & Auth UI)"]
        Attach["UsbBridgeAttachActivity (enabled=false default)"]
        IPC <--> Hub
        Setup --> Hub
        Attach --> Hub
    end

    CLI -- "VUSB_CTL_MAGIC ('USB1') /run/user/0/usb.sock" --> Server
    Client -- "IUsbBridgeService (Mutual Single-Signer Verified)" --> IPC
    Hub -- "IUsbBridgeCallback (FLAG_ONEWAY)" --> Client
```

### Static & Binary Hardening Invariants

Enforced statically by [`tools/check-arch.sh`](../tools/check-arch.sh) and on every built APK by [`tools/verify-apk.py`](../tools/verify-apk.py):

- **Zero Android permissions**: `AndroidManifest.xml` declares **0** `<uses-permission>`, `<uses-permission-sdk-23>`, or `<permission*>` elements (zero `INTERNET`, zero storage, zero location). Only `<uses-feature android:name="android.hardware.usb.host" android:required="false" />` is declared.
- **Default-disabled attach trampoline**: `UsbBridgeAttachActivity` declares `android:enabled="false"`, `android:excludeFromRecents="true"`, `android:noHistory="true"`, and binds `@xml/usb_device_filter`. Installing UsbBridge never hijacks USB plug-ins unless the user enables it locally inside `UsbBridgeSetupActivity`.
- **Hardened `<application>` & metadata**: `android:allowBackup="false"`, `android:fullBackupContent="false"`, `android:extractNativeLibs="false"`, `android:usesCleartextTraffic="false"`, `<queries><package android:name="today.honkai.oronix" /></queries>`, and `<meta-data android:name="today.honkai.oronix.usbbridge.PROTOCOL_VERSION" android:value="1" />`.
- **Zero native `.so` & zero AndroidX, verified static CLI asset**: `0` `lib/` or `*.so` ZIP entries, `0` `NATIVE` DEX methods, `0` `Landroidx/` / `AlertDialog` / `Spinner` type references. Bundles the static `aarch64-linux-musl` multi-call CLI asset at `assets/bin/arm64-v8a/oronix-usb-tools` (DEFLATE-compressed, verified by Gate 6 for `ELF64 LE EM_AARCH64`, `0 PT_INTERP`, and `0 DT_NEEDED`; the companion APK itself never executes it, and the legacy APK size cap has been removed).

---

## 2. Mutual Single-Signer & Exclusive-UID Verification

Both `UsbBridgeProtocol.ServiceStub.onTransact()` and `UsbBridgeProtocol.CallbackStub.onTransact()` invoke `isCallerAuthorized(Binder.getCallingUid())` **before reading a single Parcel byte**. Unauthorized callers receive `SecurityException` immediately.

Verification is performed by the shared `CompanionPackageVerifier` (via `UsbBridgeVerifier`):

1. Wraps `PackageManager` queries in `Binder.clearCallingIdentity()` / `Binder.restoreCallingIdentity()`.
2. Enforces multi-user / work-profile safe application UID checks: `uid >= FIRST_APPLICATION_UID && (uid % 100_000) >= FIRST_APPLICATION_UID && uid != Process.myUid()`.
3. Enforces exclusive single-package UID ownership (`getPackagesForUid(uid).length == 1` matching `today.honkai.oronix` or `today.honkai.oronix.usbbridge`).
4. Verifies `PackageManager.checkSignatures() == SIGNATURE_MATCH`, rejects multi-signer APKs (`signingInfo.hasMultipleSigners()`), and performs constant-time SHA-256 comparison via `MessageDigest.isEqual()`.

---

## 3. Runtime Security, Concurrency & FD Ownership

- **Companion-owned policy ceiling**: `UsbBridgeHub` persists `policy` in companion-private `usbbridge_prefs` (`POLICY_OFF = 0`, `POLICY_ASK = 1` *(default)*, `POLICY_ALLOW_ATTACH = 2`). Only local interaction in `UsbBridgeSetupActivity` can modify it. When `POLICY_OFF`, every Binder transaction (`TX_LIST_DEVICES`, `TX_REQUEST_PERMISSION`, `TX_OPEN_DEVICE`) fails closed, including a post-open re-check in `openDeviceIpc()` to close TOCTOU windows.
- **API 29+ `getSerialNumber()` & API 31+/33+ broadcast hygiene**:
  - `UsbDevice.getSerialNumber()` is never called without `usbManager.hasPermission(dev)` and always catches `SecurityException`.
  - Dynamic permission broadcast (`today.honkai.oronix.usbbridge.USB_PERMISSION`) is registered with `Context.RECEIVER_NOT_EXPORTED` on API 33+, uses an explicit package `Intent` + `PendingIntent.FLAG_MUTABLE` on API 31+, and verifies `usbManager.hasPermission(dev)` in addition to `EXTRA_PERMISSION_GRANTED`.
- **Zero retained USB file descriptors**:
  - `openDeviceIpc()` calls `UsbDeviceConnection conn = usbManager.openDevice(dev)` → duplicates via `ParcelFileDescriptor.fromFd(conn.getFileDescriptor())` → closes `conn` immediately in `finally`.
  - `ServiceStub` writes `pfd` with `Parcelable.PARCELABLE_WRITE_RETURN_VALUE` and unconditionally calls idempotent `closeQuietly(pfd)` in `finally`.
  - `ServiceProxy` deserializes strictly via `ParcelFileDescriptor.CREATOR.createFromParcel(reply)` (zero generic `readParcelable()` gadget surface).
- **Strict leaf mutex**: `UsbBridgeHub.lock` is never held across Binder IPC (`linkToDeath`, `unlinkToDeath`, `isBinderAlive`, `FLAG_ONEWAY` callbacks), `UsbManager` calls, `PackageManager` calls, `BroadcastReceiver` registration, or `SharedPreferences` I/O.

---

## 4. Frozen Binder IPC v1 Wire Contract (`UsbBridgeProtocol`)

| Constant | Value |
| :--- | :--- |
| `PROTOCOL_VERSION` | `1` (`today.honkai.oronix.usbbridge.PROTOCOL_VERSION`) |
| `SERVICE_DESCRIPTOR` | `"today.honkai.oronix.usb.IUsbBridgeService"` |
| `CALLBACK_DESCRIPTOR` | `"today.honkai.oronix.usb.IUsbBridgeCallback"` |

### `IUsbBridgeService` (Host → Companion)

| Transaction | Code | Mode | Request Parcel *(after interface token)* | Reply Parcel |
| :--- | :--- | :--- | :--- | :--- |
| `TX_GET_STATUS` | `FIRST_CALL_TRANSACTION + 0` (`1`) | Sync | *(none)* | `noException`, `int32 protocolVersion`, `int32 statusFlags` |
| `TX_REGISTER_SESSION` | `FIRST_CALL_TRANSACTION + 1` (`2`) | Sync | `int32 clientProtocolVersion`, `IBinder callbackBinder` | `noException`, `int32 protocolVersion`, `int32 sessionToken`, `int32 statusFlags` |
| `TX_UNREGISTER_SESSION` | `FIRST_CALL_TRANSACTION + 2` (`3`) | `FLAG_ONEWAY` | `int32 sessionToken` | *(none)* |
| `TX_LIST_DEVICES` | `FIRST_CALL_TRANSACTION + 3` (`4`) | Sync | `int32 sessionToken` | `noException`, `int32 statusFlags`, `int32 count (0..32)`, `count * devicePrimitiveRecord` |
| `TX_REQUEST_PERMISSION` | `FIRST_CALL_TRANSACTION + 4` (`5`) | Sync | `int32 sessionToken`, `int32 busNum`, `int32 devNum` | `noException`, `int32 permResult` |
| `TX_OPEN_DEVICE` | `FIRST_CALL_TRANSACTION + 5` (`6`) | Sync | `int32 sessionToken`, `int32 busNum`, `int32 devNum`, `int32 openFlags` | `noException`, `int32 openResult`, `int32 hasFd (0\|1)`, optional `ParcelFileDescriptor` |

### `IUsbBridgeCallback` (Companion → Host)

| Transaction | Code | Mode | Request Parcel *(after interface token)* |
| :--- | :--- | :--- | :--- |
| `TX_CB_STATE_CHANGED` | `FIRST_CALL_TRANSACTION + 0` (`1`) | `FLAG_ONEWAY` | `int32 sessionToken`, `int32 statusFlags` |
| `TX_CB_DEVICES_CHANGED` | `FIRST_CALL_TRANSACTION + 1` (`2`) | `FLAG_ONEWAY` | `int32 sessionToken`, `int32 statusFlags`, `int32 reasonCode` |
| `TX_CB_PERMISSION_RESULT` | `FIRST_CALL_TRANSACTION + 2` (`3`) | `FLAG_ONEWAY` | `int32 sessionToken`, `int32 busNum`, `int32 devNum`, `int32 granted (0\|1)` |

### `statusFlags` Bitfield

| Bits | Mask | Constant | Meaning |
| ---: | :--- | :--- | :--- |
| `0` | `0x000001` | `STATUS_USB_HOST_SUPPORTED` | Device supports Android USB Host API |
| `1` | `0x000002` | `STATUS_SERVICE_READY` | `UsbManager` initialized and service ready |
| `2` | `0x000004` | `STATUS_ATTACH_HANDLER_ENABLED` | Opt-in `UsbBridgeAttachActivity` is enabled |
| `8..9` | `0x000300` | `STATUS_POLICY_MASK` (`<< 8`) | Companion policy (`0=OFF`, `1=ASK`, `2=ALLOW_ATTACH`) |
| `16..21` | `0x3F0000` | `STATUS_ATTACHED_COUNT_MASK` (`<< 16`) | Attached USB device count (`0..32`) |

---

## 5. Frozen Native Unix Socket Protocol (`cli/jx_vusb_proto.h`)

Used between `cli/oronix-usb.c` (or `janux/src/jx_vusb.c`) and Oronix host `UsbServer` over `AF_UNIX` `SOCK_SEQPACKET` (default container path `/run/user/0/usb.sock`):

- `VUSB_CTL_MAGIC = 0x55534231U` (`"USB1"`), `VUSB_PROTO_VER = 1U`, `VUSB_MAX_PAYLOAD_LEN = 16384U`, `VUSB_MAX_UEVENT_LEN = 4096U`.
- Operations: `VUSB_OP_OPEN (1)`, `VUSB_OP_LIST (2)`, `VUSB_OP_REQ_PERM (3)`, `VUSB_OP_STATUS (4)`, `VUSB_OP_SUBSCRIBE_UEVENT (5)` (keeps the `SOCK_SEQPACKET` connection open to receive non-blocking NUL-delimited Linux kernel uevent datagrams `<= VUSB_MAX_UEVENT_LEN`).
- Request (`struct vusb_ctl_req`, 16 B): `magic`, `version`, `op`, `bus (1..127)`, `dev (1..127)`, `flags`.
- Response (`struct vusb_ctl_resp`, 16 B + optional UTF-8 payload + optional `SCM_RIGHTS` FD when `VUSB_RESP_F_HAS_FD` is set): `magic`, `version`, `flags`, `err` (`0` or negative Linux errno), `payload_len`.
- Device minor formula: `((bus - 1) * 128) + (dev - 1)` on Linux char major `189` (`USB_CHAR_MAJOR`).

---

## 6. Frozen Virtual TTY Wire Protocol (`cli/jx_vtty_proto.h`) & Standalone CLIs

- **Frozen `VTTY_MAGIC` (`"TTY1"`) v1 wire contract (`cli/jx_vtty_proto.h`)**:
  - Byte-for-byte synced with `wmdroid/janux/include/jx_vtty_proto.h` (`make check-sync`).
  - Canonical guest directory `/run/oronix/vtty` exposing `data` (`SOCK_STREAM` with synchronous 8-byte `struct vtty_open_ack` + abstract client bind address `\0oxtt:<a|u><idx><r|w>:<16-hex-cookie>`) and `ctl` (`SOCK_SEQPACKET` carrying 40B `struct vtty_ctl_req` / 16B `struct vtty_ctl_resp` for Linux LP64 `TCGETS`/`TCSETS*`/`TCGETS2`/`TCSETS*2`/`TIOCM*`/`TIOCOUTQ`/`TCSBRK`/`TCFLSH`/`TIOCSBRK`/`TIOCCBRK`/`TIOCEXCL`/`TIOCNXCL` and `VTTY_CMD_FLOCK`).
- **`oronix-usb-serial` (`cli/oronix-usb-serial.c`) & `--vtty-daemon` (`cli/vtty_daemon.c`)**:
  - Shared 5-chipset protocol, descriptor parser, and transport declarations live in `cli/usb_serial_internal.h`; supports CDC-ACM (including WCH CH343 `1a86:55d3` / CH9102 `1a86:55d4` CDC-first with CH340 fallback), WCH CH340/CH341, Silicon Labs CP210x, FTDI (with per-packet 2-byte status header stripping), and Prolific PL2303/PL2303G.
  - **Loopback-by-default security**: `--rfc2217 [host:]port` defaults to `127.0.0.1` and strictly refuses non-loopback bind addresses (`0.0.0.0`, `[::]`, LAN IPs) unless `--allow-non-loopback` is explicitly passed. RFC 2217 subnegotiations enforce a bounded 64-byte DoS cap and full `IAC (0xFF)` escaping in both directions.
  - **`--vtty-daemon` runtime hardening (`cli/vtty_daemon.c`)**:
    - Single-threaded async URB engine with lazy USB interface claiming (never opens `usbfs` during sysfs enumeration; leaves non-serial composite interfaces such as ESP32-S3 JTAG untouched) and 10s unplug slot grace reservation.
    - **Real-deadline `poll()` sleep**: sleeps until the earliest pending deadline (`next_rescan_ms`, `next_uevent_retry_ms`, active `PEND_*` ctl deadline, or `SLOT_RESERVED` `grace_until_ms`, capped at 60s) with no 20 Hz idle timer polling.
    - **Conditional `dev-view` with real `/dev` snapshot**: `<vttyDir>/dev-view` is absent when 0 active virtual ports exist (so `janux` falls back directly to real host `/dev`), atomically staged (`dev-view.tmp` → `rename`) from a best-effort `/dev` snapshot plus SELinux-safe probes (`input`, `bus`, `dri`, `hidraw0..15`) and standard baselines on `0 → >0` transition, and atomically removed when active count drops back to `0`.
    - **Exclusive `.lock` & inode-guarded cleanup**: acquires non-blocking `flock(LOCK_EX | LOCK_NB)` on `<vttyDir>/.lock` before touching `<vttyDir>`, records `(st_dev, st_ino)` of its bound `ctl`/`data` sockets, and verifies socket ownership before unlinking sockets or cleaning subdirectories on shutdown.
- **`oronix-usb-flash` (`cli/oronix-usb-flash.c`)**:
  - Implements SCSI Bulk-Only Transport (`class=0x08, subclass=0x06, protocol=0x50`) with strict 31B CBW (`USBC`) / 13B CSW (`USBS`) signature, tag, status, and residue validation plus `USBDEVFS_CLEAR_HALT` / BOT Reset Recovery on STALL or Phase Error.
  - **Fail-safe destructive write guards**: defaults to read-only `--info` (with `--reattach`); `--write` refuses execution without `--yes-overwrite-device`, rejects empty/non-regular/oversized images with overflow-safe `uint64_t` LBA checks, bounds transfers to 64 KiB chunks (`WRITE(10)`/`WRITE(16)`), flushes via `SYNCHRONIZE CACHE (10)`, and supports full byte-for-byte `--verify`.
- **Static multi-call binary (`cli/oronix_usb_tools_main.c`)**:
  - Combines `oronix-usb`, `oronix-usb-serial` (`+ vtty_daemon.c`), and `oronix-usb-flash` into `assets/bin/arm64-v8a/oronix-usb-tools`, dispatching on `basename(argv[0])` or `argv[1]`.
