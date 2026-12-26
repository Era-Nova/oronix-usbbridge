# Changelog

All notable changes to **Oronix UsbBridge** (`today.honkai.oronix.usbbridge`) are documented in this file.
Each release entry is automatically extracted by `.github/workflows/release.yml` when pushing a `v*` tag (publishing only top-level `- ...` summary bullets to GitHub Releases and Telegram while keeping indented `  - ...` details here).

## Unreleased

### 中文

#### 优化改进
- 发版流水线支持自动发布去中心化 `release-meta` 清单与防降级校验
  - 新增纯 Python 标准库清单生成器 `tools/gen-release-manifest.py` 与单元测试 `tools/test_gen_release_manifest.py`，严格校验 Schema v1、官方组织 URL 白名单、`id`/`packageName`/`minHostVersionCode`（默认 `28`）与 SHA-256
  - `.github/workflows/release.yml` 在每次发版附带 `release-manifest.json` 资产；正式版标签（不含 `-`）使用掩码环境变量鉴权与 `--check-downgrade-against` 防降级检查自动推送单提交孤立分支 `release-meta`，供 `Oronix >= 0.5.10` 单跳直读检查更新

### English

#### Improved
- Auto-publish decentralized `release-meta` manifests with anti-downgrade guard in the release workflow
  - Adds pure-stdlib `tools/gen-release-manifest.py` and offline `tools/test_gen_release_manifest.py` validating Schema v1, official org URL allowlists, `id`/`packageName`/`minHostVersionCode` (`28`), and release APK SHA-256
  - Updates `.github/workflows/release.yml` to attach `release-manifest.json` on every release and automatically publish a single-commit orphan `release-meta` branch on stable tags (with masked env auth and `--check-downgrade-against` downgrade protection) for single-hop discovery in `Oronix >= 0.5.10`

## v1.0.0 (2026-12-26)

### 中文

#### 新增功能
- 发布独立零网络权限 USB Host 伴生应用（`v1.0.0` / `versionCode 1`）
  - 建立独立仓 [`Era-Nova/oronix-usbbridge`](https://github.com/Era-Nova/oronix-usbbridge)，以纯 Java 11、零 Android 权限（零 `INTERNET`）、零原生 `.so` 与零 AndroidX 构建约 `42 KB`（R8）伴生 APK（`today.honkai.oronix.usbbridge`，`minSdk=29`，`targetSdk=35`）（[`714c092`](https://github.com/Era-Nova/oronix-usbbridge/commit/714c092)）
  - 实现冻结的 **Binder IPC v1** 契约（`IUsbBridgeService` / `IUsbBridgeCallback`、`PROTOCOL_VERSION = 1`），读取任意 Parcel 字节前执行双向单签名 SHA-256 与独占 UID 鉴权，并支持无句柄泄漏的 `ParcelFileDescriptor` 实时移交
  - 加固 `UsbBridgeAttachActivity` 与描述符缓存：严格对照 `UsbManager.getDeviceList()` 校验真实设备防伪造意图、`POLICY_OFF` 下彻底短路并防抖通知，仅缓存完整 `>= 18 B` 原始描述符并在 `openDeviceIpc()` 热更新（[`e9db18a`](https://github.com/Era-Nova/oronix-usbbridge/commit/e9db18a)）
- 提供伴侣侧访问策略上限与默认关闭的可选 USB 插入接管器
  - `UsbBridgeSetupActivity` 提供零 AndroidX 日夜模式界面，支持查看 USB Host 状态与 Oronix 签名校验结果、本地调整策略上限（`关闭` / `按需询问` / `插入时自动请求授权`）以及一键触发系统 USB 授权
  - `UsbBridgeAttachActivity` 默认声明 `android:enabled="false"`，安装插件不会抢占其他应用的 USB 插入弹窗，仅在用户主动开启后生效
- 内置零依赖 C11 Linux 命令行工具套件（`oronix-usb`、`oronix-usb-serial` 与 `oronix-usb-flash`）
  - `cli/oronix-usb.c` 基于冻结的 `VUSB_CTL_MAGIC`（`"USB1"`）`AF_UNIX` `SOCK_SEQPACKET` + `SCM_RIGHTS` 协议提供 `termux-usb` 兼容控制（`-l` / `-v` / `--json`、`-r`、`-e` 导出 `ORONIX_USB_FD`、`--status`），同步扩展 `VUSB_OP_SUBSCRIBE_UEVENT` 实时热插拔协议（[`714c092`](https://github.com/Era-Nova/oronix-usbbridge/commit/714c092)、[`b09cf1c`](https://github.com/Era-Nova/oronix-usbbridge/commit/b09cf1c)）
  - `cli/oronix-usb-serial.c` 实现纯 C11 用户态 USB 转串口桥接（CDC-ACM、CH340/CH341/CH9102/CH343、CP210x、FTDI、PL2303），提供默认回环强制校验的 RFC 2217 服务（支持 `esptool` 原生波特率切换与 DTR/RTS 自动复位）与安全符号链接 PTY 模式（[`b09cf1c`](https://github.com/Era-Nova/oronix-usbbridge/commit/b09cf1c)、[`0cbef65`](https://github.com/Era-Nova/oronix-usbbridge/commit/0cbef65)）
  - `cli/oronix-usb-flash.c` 实现纯 C11 USB 大容量存储 SCSI/BOT 工具，支持默认只读 `--info`、`O_NOFOLLOW` 安全导出 `--read`，以及双重防误写确认的 `--write --yes-overwrite-device --verify`（支持 `READ/WRITE(16)`、`SYNCHRONIZE CACHE` 与全量回读校验）（[`b09cf1c`](https://github.com/Era-Nova/oronix-usbbridge/commit/b09cf1c)、[`0cbef65`](https://github.com/Era-Nova/oronix-usbbridge/commit/0cbef65)）
- 配备免 Gradle/NDK 构建体系、多维安全门禁与双语文档
  - 提供独立 `Makefile`、5 项静态门禁（`tools/check-arch.sh`）、7 项 APK/DEX/单签名门禁（`tools/verify-apk.py`）、4 Java + `jx_vusb_proto.h` 逐字节同步校验（`tools/check-contract-sync.sh`）、纯 JVM 单测（177 断言）与 3 套 C11 CLI 单测（450 断言，`-Werror`），以及自动生成 `updates-v1.json` `"usbbridge"` 片段的 CI/发版工作流

### English

#### Added
- Release the standalone zero-network USB Host companion APK (`v1.0.0` / `versionCode 1`)
  - Establishes [`Era-Nova/oronix-usbbridge`](https://github.com/Era-Nova/oronix-usbbridge) as a pure Java 11, zero-permission (zero `INTERNET`), zero-native-`.so`, zero-AndroidX companion APK (`today.honkai.oronix.usbbridge`, `minSdk=29`, `targetSdk=35`, `~42 KB` R8 release build) ([`714c092`](https://github.com/Era-Nova/oronix-usbbridge/commit/714c092))
  - Implements the frozen **Binder IPC v1** contract (`IUsbBridgeService` / `IUsbBridgeCallback`, `PROTOCOL_VERSION = 1`) with pre-Parcel mutual single-signer SHA-256 verification, exclusive-UID enforcement, and zero-leak `ParcelFileDescriptor` handoff
  - Hardens `UsbBridgeAttachActivity` and descriptor caching by validating incoming devices against live `UsbManager.getDeviceList()`, short-circuiting under `POLICY_OFF` with notification debouncing, and caching only valid `>= 18 B` raw descriptors refreshed on `openDeviceIpc()` ([`e9db18a`](https://github.com/Era-Nova/oronix-usbbridge/commit/e9db18a))
- Provide a companion-owned policy ceiling and default-disabled opt-in USB attach handler
  - `UsbBridgeSetupActivity` offers a zero-AndroidX DayNight UI for inspecting USB Host capability and Oronix signature verification, adjusting the local policy ceiling (`Off` / `Ask on demand` / `Allow auto-prompt`), and authorizing attached devices in one tap
  - `UsbBridgeAttachActivity` defaults to `android:enabled="false"` in `AndroidManifest.xml` so installing the companion never hijacks USB plug-in prompts unless explicitly enabled by the user
- Ship zero-dependency C11 Linux CLI tools (`oronix-usb`, `oronix-usb-serial`, and `oronix-usb-flash`)
  - `cli/oronix-usb.c` implements the frozen `VUSB_CTL_MAGIC` (`"USB1"`) `AF_UNIX` `SOCK_SEQPACKET` + `SCM_RIGHTS` protocol (`-l` / `-v` / `--json`, `-r`, `termux-usb`-compatible `-e` with `ORONIX_USB_FD`, `--status`), plus the `VUSB_OP_SUBSCRIBE_UEVENT` live hotplug wire extension ([`714c092`](https://github.com/Era-Nova/oronix-usbbridge/commit/714c092), [`b09cf1c`](https://github.com/Era-Nova/oronix-usbbridge/commit/b09cf1c))
  - `cli/oronix-usb-serial.c` adds a pure-C11 userspace USB-to-Serial bridge (CDC-ACM, CH340/CH341/CH9102/CH343, CP210x, FTDI, PL2303) with loopback-verified RFC 2217 (`esptool` baudrate switching + DTR/RTS auto-reset) and safe owned-symlink PTY mode ([`b09cf1c`](https://github.com/Era-Nova/oronix-usbbridge/commit/b09cf1c), [`0cbef65`](https://github.com/Era-Nova/oronix-usbbridge/commit/0cbef65))
  - `cli/oronix-usb-flash.c` adds a pure-C11 USB Mass Storage SCSI/BOT inspector, `O_NOFOLLOW`-hardened `--read` exporter, and guarded `--write --yes-overwrite-device --verify` image flasher (`READ/WRITE(16)`, `SYNCHRONIZE CACHE`, and full readback verification) ([`b09cf1c`](https://github.com/Era-Nova/oronix-usbbridge/commit/b09cf1c), [`0cbef65`](https://github.com/Era-Nova/oronix-usbbridge/commit/0cbef65))
- Include Gradle-free / NDK-free builds, multi-layer verification gates & bilingual documentation
  - Provides `Makefile`, 5-point static gate (`tools/check-arch.sh`), 7-point binary/DEX/signer gate (`tools/verify-apk.py`), byte-for-byte sync gate across 4 Java contracts + `jx_vusb_proto.h` (`tools/check-contract-sync.sh`), pure-JVM `UsbBridgeLogicTest` (177 assertions), 3 C11 CLI test suites (450 assertions, `-Werror`), CI/Release workflows with `updates-v1.json` `"usbbridge"` snippet output, and EN / `zh-CN` docs
