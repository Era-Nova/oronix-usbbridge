# Changelog

All notable changes to **Oronix UsbBridge** (`today.honkai.oronix.usbbridge`) are documented in this file.
Each release entry is automatically extracted by `.github/workflows/release.yml` when pushing a `v*` tag.

## v1.0.0 (2026-12-26)

### 中文

#### 新增功能
- **发布首个独立 `Oronix UsbBridge` 零网络权限 USB Host 伴生 APK（`versionCode 1`、`versionName 1.0.0`）**：
  - 独立仓库 [`Era-Nova/oronix-usbbridge`](https://github.com/Era-Nova/oronix-usbbridge) 提供纯 Java 11、零 Android 权限（零 `INTERNET`）、零原生 `.so`、零 AndroidX 的伴生包（`today.honkai.oronix.usbbridge`，`minSdk=29`，`targetSdk=35`，R8 正式包约 `45 KB`）。
  - 实现冻结的 **Binder IPC v1** 协议（`IUsbBridgeService` / `IUsbBridgeCallback`、`PROTOCOL_VERSION = 1`），在读取任意 Parcel 字节前执行双向单签名 SHA-256 与独占 UID 鉴权，并支持无句柄泄漏的 `ParcelFileDescriptor` 实时移交。
- **伴侣侧本地安全策略上限与默认关闭的可选 USB 插入接管器**：
  - `UsbBridgeSetupActivity` 提供零 AndroidX 日夜模式界面，支持查看 USB Host 能力与 Oronix 签名状态、本地调整伴侣访问策略上限（`关闭` / `按需询问` / `插入时自动请求授权`）、查看已连接 USB 外设并一键触发 Android 系统 USB 权限授权。
  - `UsbBridgeAttachActivity` 在 `AndroidManifest.xml` 中默认声明 `android:enabled="false"`，安装本插件不会抢占其他应用的 USB 插入弹窗，仅在用户主动开启后生效。
- **内置可移植 Linux 命令行工具 `cli/oronix-usb.c`（兼容 `termux-usb` 工作流）**：
  - 基于冻结的 `VUSB_CTL_MAGIC`（`"USB1"`）`AF_UNIX` `SOCK_SEQPACKET` + `SCM_RIGHTS` 协议实现 `-l` / `-v` / `--json`、`-r <dev>`、`-e <cmd> [args...] <dev>`（清除 `FD_CLOEXEC` 并注入 `ORONIX_USB_FD`）与 `--status`，并附带实时 mock server 主机单元测试 `cli/test_oronix_usb.c`。
- **完整免 Gradle / 免 NDK 构建、静态与二进制安全门禁、CI/发版流水线与双语文档**：
  - 配备独立 `Makefile`、5 项静态门禁（`tools/check-arch.sh`）、7 项纯 Python APK/DEX/签名门禁（`tools/verify-apk.py`）、共享契约逐字节校验（`tools/check-contract-sync.sh`）、纯 JVM 单元测试（`UsbBridgeLogicTest`）以及自动生成 `updates-v1.json` `"usbbridge"` 片段的 CI/发版工作流。

### English

#### Added
- **Initial standalone release of Oronix UsbBridge zero-network USB Host companion APK (`versionCode 1`, `versionName 1.0.0`)**:
  - Establishes [`Era-Nova/oronix-usbbridge`](https://github.com/Era-Nova/oronix-usbbridge) as a pure Java 11, zero-permission (zero `INTERNET`), zero-native-`.so`, zero-AndroidX companion APK (`today.honkai.oronix.usbbridge`, `minSdk=29`, `targetSdk=35`, `~45 KB` R8 release build).
  - Implements the frozen **Binder IPC v1** contract (`IUsbBridgeService` / `IUsbBridgeCallback`, `PROTOCOL_VERSION = 1`) with pre-Parcel mutual single-signer SHA-256 peer verification, exclusive-UID enforcement, and zero-leak `ParcelFileDescriptor` handoff.
- **Companion-owned local access policy ceiling and default-disabled opt-in USB attach handler**:
  - `UsbBridgeSetupActivity` provides a zero-AndroidX DayNight UI displaying USB Host capability, Oronix signature verification status, local policy ceiling (`Off` / `Ask on demand` / `Allow auto-prompt`), opt-in USB attach handler toggle, and a live USB device list with one-tap Android `UsbManager` permission authorization.
  - `UsbBridgeAttachActivity` defaults to `android:enabled="false"` in `AndroidManifest.xml` so installing the companion never hijacks USB plug-in prompts unless explicitly opted in.
- **Portable standalone Linux CLI (`cli/oronix-usb.c`) with `termux-usb`-compatible workflow**:
  - Implements the frozen `VUSB_CTL_MAGIC` (`"USB1"`) `AF_UNIX` `SOCK_SEQPACKET` + `SCM_RIGHTS` protocol with `-l` / `-v` / `--json`, `-r <dev>`, `-e <cmd> [args...] <dev>` (clears `FD_CLOEXEC`, exports `ORONIX_USB_FD`, appends `<fd>` to `argv`), and `--status`, backed by live mock-server C unit tests (`cli/test_oronix_usb.c`).
- **Gradle-free / NDK-free build system, static & binary gates, CI/Release workflows & bilingual documentation**:
  - Ships `Makefile`, 5-point static architecture gate (`tools/check-arch.sh`), 7-point pure-Python binary/DEX/signer gate (`tools/verify-apk.py`), vendored-contract sync check (`tools/check-contract-sync.sh`), pure-JVM `UsbBridgeLogicTest`, GitHub Actions CI & Release workflows (with `updates-v1.json` `"usbbridge"` snippet generation), and complete EN / `zh-CN` docs.
