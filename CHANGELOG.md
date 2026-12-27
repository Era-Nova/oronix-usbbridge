# Changelog

All notable changes to **Oronix UsbBridge** (`today.honkai.oronix.usbbridge`) are documented in this file.
Each release entry is automatically extracted by `.github/workflows/release.yml` when pushing a `v*` tag (publishing only top-level `- ...` summary bullets to GitHub Releases and Telegram while keeping indented `  - ...` details here).

## v1.1.0 (2026-12-27)

### 中文

#### 新增功能
- 新增 `--vtty-daemon` 虚拟串口引擎与静态 ARM64 多合一工具资产 `oronix-usb-tools`
  - 同步冻结协议头文件 `cli/jx_vtty_proto.h`（`VTTY_MAGIC` `"TTY1"` v1）并纳入 `tools/check-arch.sh` 与 `tools/check-contract-sync.sh` 逐字节校验
  - 新增静态 `aarch64-linux-musl` 多合一入口 `cli/oronix_usb_tools_main.c`（合并 `oronix-usb`、`oronix-usb-serial` 与 `oronix-usb-flash`），随伴生 APK 内嵌于 `assets/bin/arm64-v8a/oronix-usb-tools`（仍保持零权限、零 `lib/*.so`、零 `NATIVE` DEX），并在 `tools/verify-apk.py` 门禁 6 校验 `ELF64 LE EM_AARCH64`、零 `PT_INTERP` 与零 `DT_NEEDED`

#### 优化改进
- 拆分 `cli/vtty_daemon.c` 并修复 `--vtty-daemon` 空闲功耗、`/dev` 枚举退化与并发退出竞态
  - 将 `--vtty-daemon` 从 `cli/oronix-usb-serial.c` 独立拆分至 `cli/vtty_daemon.c` 与内部头文件 `cli/usb_serial_internal.h`，支持 CDC-ACM、WCH CH343（`1a86:55d3`）/CH340、CP210x、FTDI 与 PL2303
  - 消除 50 ms 空闲 `poll()` 轮询钳制，改为按 `next_rescan_ms`、`next_uevent_retry_ms`、活跃 `PEND_*` 超时及 `SLOT_RESERVED` `grace_until_ms` 精确休眠（降低空闲唤醒约 95%）
  - 将 `<vttyDir>/dev-view` 改为按需原子创建/销毁：0 个活跃虚拟串口时不创建（回退真实 `/dev`），0→>0 时先经 `dev-view.tmp` 最佳努力快照真实 `/dev` 并叠加 SELinux 兼容探测（`input`/`bus`/`dri`/`hidraw0..15`）与基线节点后原子 `rename`，归零时原子移除
  - 启动时先对 `<vttyDir>/.lock` 获取非阻塞排他 `flock` 防止重复实例破坏目录，并在退出前校验 `ctl`/`data` 套接字 `(st_dev, st_ino)` 防止旧进程误删新守护进程套接字；新增覆盖上述行为及 `_FORTIFY_SOURCE=3` 的 `cli/test_vtty_daemon.c` 回归测试
- 增强 `Makefile` 与 CI/发版工作流的 ARM64 静态 musl 资产构建可移植性
  - `Makefile` 新增 `PREBUILT_USB_TOOLS_ASSET` 复用机制，并为原生 ARM64 `musl-gcc` 自动切换 `-static -no-pie -Wl,--gc-sections`（跨编译 `aarch64-*-musl-gcc` 保持 `-static-pie`）
  - `.github/workflows/ci.yml` 与 `.github/workflows/release.yml` 新增 `ubuntu-24.04-arm` 原生 `build-usb-tools` 任务（`musl-tools`、ARM64 `make test-cli`、`make usb-tools-asset` 与 `readelf` 0 `PT_INTERP`/0 `DT_NEEDED` 校验），供下游 APK 任务消费
- 发版流水线支持自动发布去中心化 `release-meta` 清单与防降级校验
  - 新增纯 Python 标准库清单生成器 `tools/gen-release-manifest.py` 与单元测试 `tools/test_gen_release_manifest.py`，严格校验 Schema v1、官方组织 URL 白名单、`id`/`packageName`/`minHostVersionCode`（默认 `28`）与 SHA-256
  - `.github/workflows/release.yml` 在每次发版附带 `release-manifest.json` 资产；正式版标签（不含 `-`）使用掩码环境变量鉴权与 `--check-downgrade-against` 防降级检查自动推送单提交孤立分支 `release-meta`，供 `Oronix >= 0.5.10` 单跳直读检查更新

### English

#### Added
- Add `--vtty-daemon` virtual serial engine and static ARM64 multi-call asset `oronix-usb-tools`
  - Syncs the frozen `cli/jx_vtty_proto.h` (`VTTY_MAGIC` `"TTY1"` v1) contract and enforces byte-for-byte parity in `tools/check-arch.sh` and `tools/check-contract-sync.sh`
  - Adds the multi-call dispatcher `cli/oronix_usb_tools_main.c` (`oronix-usb`, `oronix-usb-serial`, `oronix-usb-flash`) embedded as static `aarch64-linux-musl` `assets/bin/arm64-v8a/oronix-usb-tools` (preserving 0 permissions, 0 `lib/*.so`, 0 `NATIVE` DEX) with Gate 6 ELF64 `EM_AARCH64` / 0 `PT_INTERP` / 0 `DT_NEEDED` verification in `tools/verify-apk.py`

#### Improved
- Split `cli/vtty_daemon.c` and harden `--vtty-daemon` idle power, `/dev` enumeration, and concurrent shutdown safety
  - Extracts `--vtty-daemon` out of `cli/oronix-usb-serial.c` into `cli/vtty_daemon.c` with shared internal header `cli/usb_serial_internal.h` across all 5 serial chipsets including CH343 (`1a86:55d3`) CDC-first/CH340 fallback
  - Replaces the 50 ms `poll()` clamp with exact earliest-deadline sleep across `next_rescan_ms`, `next_uevent_retry_ms`, active `PEND_*` ctl deadlines, and `SLOT_RESERVED` `grace_until_ms` (~95% fewer idle wakeups)
  - Makes `<vttyDir>/dev-view` conditional and atomic: absent at 0 active ports (transparent fallback to real `/dev`), staged via `dev-view.tmp` with best-effort real `/dev` snapshot + SELinux-safe probes (`input`, `bus`, `dri`, `hidraw0..15`) + baseline entries on `0 -> >0` transition, and atomically removed when count returns to `0`
  - Guards daemon startup with non-blocking `flock` on `<vttyDir>/.lock` and verifies `(st_dev, st_ino)` of bound `ctl`/`data` sockets before shutdown cleanup; expands `cli/test_vtty_daemon.c` regressions and verifies `_FORTIFY_SOURCE=3 -Wall -Wextra -Werror`
- Improve ARM64 static musl asset portability across `Makefile`, CI, and release workflows
  - Adds `PREBUILT_USB_TOOLS_ASSET` support to `Makefile` and automatically selects `-static -no-pie -Wl,--gc-sections` when building with native ARM64 `musl-gcc` while preserving `-static-pie` for cross `aarch64-*-musl-gcc`
  - Adds a native `ubuntu-24.04-arm` `build-usb-tools` job (`musl-tools`, ARM64 `make test-cli`, `make usb-tools-asset`, `readelf` 0 `PT_INTERP`/0 `DT_NEEDED` gate) in `.github/workflows/ci.yml` and `.github/workflows/release.yml` feeding `PREBUILT_USB_TOOLS_ASSET` to downstream APK jobs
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
