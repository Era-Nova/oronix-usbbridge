<p align="center"><img src="assets/icon.svg" width="88" height="88" alt="Oronix UsbBridge"></p>

<div align="center">

# Oronix UsbBridge

面向 [Oronix](https://github.com/Era-Nova/oronix)（`today.honkai.oronix`）的独立零网络、零权限 Android USB Host 伴生 APK 与可移植 Linux 命令行工具，用于在免 Root Android 设备上将 USB-OTG 串口、调试器与固件烧录设备（`esptool`、`openocd`、`dfu-util`、`fastboot`、`st-flash`、`avrdude`、`libusb` 等）安全透传给 Linux 容器。

[English](README.md) | 简体中文 | [Releases](https://github.com/Era-Nova/oronix-usbbridge/releases) | [文档](#文档导航) | [Oronix 主程序](https://github.com/Era-Nova/oronix)

`Android 10+ (API 29–35)` · `纯 Java 11 + 静态 ARM64 CLI 资产` · `零权限 / 零原生 .so` · `IPC v1 / VUSB / VTTY` · `GPL-3.0 / 商业授权`

</div>

---

## 为什么要拆分为独立伴生 APK？

在免 Root 的 Android 设备上，Linux 进程直接 `open("/dev/bus/usb/BBB/DDD")` 会因 SELinux 与 DAC 限制被拒绝（`EACCES`）；唯有 Android 应用通过 `UsbManager.requestPermission()` 与 `UsbManager.openDevice()` 才能向 `system_server` 申请到真实的内核 `usbfs` 文件描述符。

Oronix 将 USB Host 桥接拆分为独立伴生包（`today.honkai.oronix.usbbridge`），原因如下：

1. **Linux 内核 UID 物理隔离**：Oronix 主进程与 `--no-sandbox` Linux 浏览器 / Electron 共享同一 UID；将 `UsbManager` 授权、访问策略上限与设备句柄打开操作隔离在独立的零权限伴生包内，可借由内核 UID 边界实现纵深防御。
2. **普通用户零负担**：不连接 USB 烧录器或开发板的用户无需安装伴生包；在 Oronix 中关闭 USB Bridge 时，主程序零唤醒、零绑定、零额外开销。
3. **绝不抢占系统 USB 插入弹窗**：即便已安装本插件，`UsbBridgeAttachActivity` 在 `AndroidManifest.xml` 中也默认 `android:enabled="false"`，只有用户在插件设置页主动开启后才会响应系统 USB 插入事件。

---

## 安全与隔离保障

| 保障项 | 实现机制 |
| :--- | :--- |
| **零 Android 权限** | 不声明任何 `<uses-permission>` / `<permission*>`（无 `INTERNET`、无存储、无定位），仅声明 `<uses-feature android:name="android.hardware.usb.host" android:required="false" />`，由静态门禁与二进制门禁双重强校验。 |
| **双向单签名证书鉴权** | `IUsbBridgeService` 与 `IUsbBridgeCallback` 每次 Binder 事务在**读取任何 Parcel 字节之前**校验 `Binder.getCallingUid()`、独占单包 UID（`today.honkai.oronix` ↔ `today.honkai.oronix.usbbridge`）、拒绝多签名 APK，并以常量时间校验 SHA-256 证书指纹一致。 |
| **伴侣侧本地策略上限** | 本地私有配置 `usbbridge_prefs` 持久化访问策略（`关闭` / `按需询问` *默认* / `插入时自动请求授权`），Oronix 无法通过 IPC 提权；策略为 `关闭` 时所有 Binder 调用默认拒绝（fail closed）。 |
| **默认禁用的可选插入接管器** | `UsbBridgeAttachActivity` 默认 `android:enabled="false"`，仅能由用户在伴侣 UI 中本地启用或关闭。 |
| **零滞留 USB 文件描述符** | `TX_OPEN_DEVICE` 通过 `ParcelFileDescriptor.fromFd()` 复制内核 FD 并在 `finally` 中立即关闭 `UsbDeviceConnection`，再经 `PARCELABLE_WRITE_RETURN_VALUE` 移交宿主并保证异常时关闭，伴侣进程绝不滞留句柄。 |
| **严格叶互斥锁与 API 29+ 防护** | `UsbBridgeHub.lock` 绝不跨越 Binder IPC、`UsbManager` 或 `PackageManager` 调用；未授权时绝不调用 `UsbDevice.getSerialNumber()`，并完整捕获 `SecurityException`。 |
| **可审计纯 Java + 静态 CLI 资产门禁** | 正式包约 `135 KB`（R8 裁剪，免 Gradle、免 NDK），**0** 个原生 `.so` 库、**0** 个 `NATIVE` DEX 方法、**0** 个 AndroidX 依赖，并加固 Manifest（`allowBackup="false"`、`fullBackupContent="false"`、`extractNativeLibs="false"`、`usesCleartextTraffic="false"`）；内嵌静态 `aarch64-linux-musl` 多合一资产 `assets/bin/arm64-v8a/oronix-usb-tools`（由门禁 6 严格校验 `ELF64 LE EM_AARCH64`、`0 PT_INTERP`、`0 DT_NEEDED`，伴生 APK 自身绝不执行该资产）。 |

[查看完整安全架构与冻结协议规范 →](docs/zh-CN/security-and-protocol.md)

---

## 伴侣访问策略

| 策略档位 | 行为说明 |
| :--- | :--- |
| **关闭（`off`）** | 拒绝来自 Oronix 的所有 USB 设备枚举、授权请求与设备打开操作（fail closed）。 |
| **按需询问（`ask`）** *（默认）* | 允许 Oronix 枚举已连接设备、按需发起 Android 系统 USB 授权对话框，并打开已授权设备；插入设备时不自动弹窗。 |
| **插入时自动请求授权（`allow_attach`）** | 检测到 USB 设备插入时自动触发 Android 系统 USB 权限确认框（仍完全遵循 Android 系统授权机制）。 |

---

## Linux 命令行工具（`cli/` 与 `oronix-usb-tools`）

本仓库提供零外部依赖的纯 C11 可移植 Linux 命令行工具套件（位于 [`cli/`](cli/)），既可独立编译运行，也合并为静态 `aarch64-linux-musl` 多合一工具 `oronix-usb-tools`（`cli/oronix_usb_tools_main.c`，随伴生 APK 打包在 `assets/bin/arm64-v8a/oronix-usb-tools`）：

### 1. `oronix-usb` — 设备枚举、授权与 FD 移交（`cli/oronix-usb.c`）

基于冻结的 `VUSB_CTL_MAGIC`（`"USB1"`）`SOCK_SEQPACKET` + `SCM_RIGHTS` 协议连接容器内 `/run/user/0/usb.sock`（兼容 `termux-usb` 使用习惯）：

```bash
oronix-usb -l                              # 列出已连接的 /dev/bus/usb/BBB/DDD 路径
oronix-usb -l -v                           # 详细表格输出（DEVICE、VID:PID、PERM、CLASS、PRODUCT）
oronix-usb -l --json                       # 输出 JSON 数组
oronix-usb --status                        # 查询 UsbBridge 伴侣状态
oronix-usb -r /dev/bus/usb/001/002         # 发起 Android USB 权限请求（亦支持 1:2 简写）
oronix-usb -e my-flasher --opt /dev/bus/usb/001/002
                                           # 通过 SCM_RIGHTS 获取真实内核 USB FD，清除 FD_CLOEXEC，
                                           # 导出 ORONIX_USB_FD=<fd> 并执行 my-flasher --opt <fd>
```

### 2. `oronix-usb-serial` — 用户态 USB 转串口桥接器与虚拟串口守护进程（`cli/oronix-usb-serial.c`、`cli/vtty_daemon.c`）

纯 C11 Linux `usbfs` 用户态串口驱动，自动识别 **CDC-ACM**（ESP32-S3/C3/C6、RP2040、Arduino Uno R4/Leonardo、STM32 VCP、WCH CH343 `1a86:55d3` / CH9102 `1a86:55d4` 优先 CDC 并支持 CH340 回退）、**WCH CH340/CH341**、**Silicon Labs CP210x**、**FTDI FT232R/H/2232/4232/FT-X**（自动剥离每包 2 字节状态头）与 **Prolific PL2303/PL2303G**。支持直接打开 `/dev/bus/usb/BBB/DDD`（经 `janux` `vusb` 透明拦截）、`--fd <N>` / `$ORONIX_USB_FD`，以及独立拆分的单线程异步 URB `--vtty-daemon` 引擎（`cli/vtty_daemon.c`，冻结协议 `VTTY_MAGIC` `"TTY1"` v1），向容器透明暴露 `/dev/ttyACM*` 与 `/dev/ttyUSB*`：

```bash
# RFC 2217 TCP 串口服务（默认仅监听 127.0.0.1；完整支持动态波特率切换与 DTR/RTS 自动复位）
oronix-usb-serial --rfc2217 4000 /dev/bus/usb/001/002
esptool.py --port rfc2217://127.0.0.1:4000 --baud 921600 chip_id

# Linux PTY 伪终端模式并创建固定软链接（适配 minicom、screen、picocom、pyserial）
oronix-usb-serial --pty /tmp/ttyUSB0 --baud 115200 /dev/bus/usb/001/002

# 单线程虚拟串口守护进程（配合 janux vtty 暴露 /dev/ttyACM* 与 /dev/ttyUSB*）
oronix-usb-serial --vtty-daemon /run/oronix/vtty

# 或配合 oronix-usb -e 继承内核 FD 运行
oronix-usb -e oronix-usb-serial --rfc2217 4000 /dev/bus/usb/001/002
```

### 3. `oronix-usb-flash` — 大容量存储 SCSI/BOT 信息检测与镜像烧录器（`cli/oronix-usb-flash.c`）

安全优先的纯 C11 USB Mass Storage Bulk-Only Transport（`class=0x08, subclass=0x06, protocol=0x50`）工具，完整实现 `INQUIRY`、`READ CAPACITY (10)/(16)`、64 KiB 分块 `READ/WRITE (10)/(16)`、`SYNCHRONIZE CACHE (10)` 与逐字节 `--verify` 回读校验：

```bash
# 只读查看 U 盘 / 读卡器信息（默认只读，退出时尝试恢复内核驱动）
oronix-usb-flash --info /dev/bus/usb/001/003

# 读取原始扇区镜像
oronix-usb-flash --read /dev/bus/usb/001/003 --offset-blocks 0 --count-blocks 2048 --out backup.img

# 写入原始磁盘镜像（必须显式指定 --yes-overwrite-device）并逐字节回读校验
oronix-usb-flash --write /dev/bus/usb/001/003 --in linux.img --yes-overwrite-device --verify
```

---

## 快速上手

系统要求：**Android 10+**（`API 29+`）、支持 Android USB Host（OTG），并安装使用**同一签名证书**构建的 **[Oronix](https://github.com/Era-Nova/oronix)**（`today.honkai.oronix`）。

1. 从 [GitHub Releases](https://github.com/Era-Nova/oronix-usbbridge/releases) 下载安装同签名 `oronix-usbbridge-v*.apk`（或使用同一密钥自行构建）。
2. 通过 USB-OTG 线连接外设（如 CH340/CP2102/FTDI 串口、ST-Link、J-Link、RP2040/ESP32、STM32 DFU、Fastboot 设备等）。
3. 打开 **Oronix UsbBridge** 确认 Oronix 签名已验证与访问策略配置，点击对应设备旁的 **授权访问**（或在 **Oronix → 设置 → USB 设备** 启用 USB Bridge 后在 Linux 侧按需触发授权）。

---

## 文档导航

| 文档 | 内容摘要 |
| :--- | :--- |
| [安全架构与冻结协议规范](docs/zh-CN/security-and-protocol.md) | UID 隔离、双向单签名校验、伴侣策略上限、Binder IPC v1、`VUSB_CTL_MAGIC`（`"USB1"`）与 `VTTY_MAGIC`（`"TTY1"`）线缆协议 |
| [从源码构建与测试](docs/zh-CN/building.md) | 免 Gradle / 免 NDK 构建、C11 CLI 编译测试、签名链、5 项静态与 7 项产物门禁、CI/发版流程 |
| [贡献者与 AI Agent 指南](AGENTS.md) | 不可突破架构红线、仓库目录与共享契约同步规范 |
| [贡献指南](CONTRIBUTING.md) | `GPL-3.0-only` 与商业双授权贡献条款及 PR 自检 |
| [更新日志](CHANGELOG.md) | 独立仓库版本历史与变更记录 |

**配套生态仓库**：[`Era-Nova/oronix`](https://github.com/Era-Nova/oronix)（Oronix 主程序） · [`Era-Nova/oronix-keyboard`](https://github.com/Era-Nova/oronix-keyboard)（KeyBridge 键盘伴侣） · [`Era-Nova/oronix-packages`](https://github.com/Era-Nova/oronix-packages)（Nix 底座、驱动与 `updates-v1.json`）

---

## 从源码构建

构建 APK 需 **JDK 11+**（推荐 JDK 21）、**Android SDK**（`build-tools` + `android.jar`）及 `aarch64-linux-musl` C 编译器（`MUSL_CC`，或传入 `PREBUILT_USB_TOOLS_ASSET`），宿主机编译测试 Linux CLI 仅需标准 C11 编译器（`cc`）——**免 Gradle、免 Android NDK**。

```bash
./tools/check-arch.sh          # 执行 5 项静态架构与 Manifest 卫生门禁
make test                      # 运行独立纯 JVM 单元测试 UsbBridgeLogicTest
make test-cli                  # 编译并测试 C11 CLI、多合一工具与 --vtty-daemon（4 套测试）
make usb-tools-asset           # 构建静态 aarch64-linux-musl 多合一资产
make apk                       # 编译、R8 裁剪、内嵌资产、签名并执行 7 项产物门禁 -> build/oronix-usbbridge.apk
make apk BUILD_TYPE=debug      # 构建未裁剪调试版 APK（d8 --debug）
make check-sync                # 比对 4 个共享 Java 契约与 jx_vusb_proto.h / jx_vtty_proto.h 和 ../../wmdroid 是否字节一致
```

[完整构建、签名与门禁指南 →](docs/zh-CN/building.md)

---

## 许可证

Oronix UsbBridge 采用 **GNU GPLv3（`GPL-3.0-only`）与商业双授权（Dual Licensing）**：

- **开源协议（`GPL-3.0-only`）**：你可以遵循 [GNU General Public License v3.0](LICENSE)（`GPL-3.0-only`）自由使用、修改和分发本项目；任何包含或基于 Oronix UsbBridge 的衍生作品在分发时均须同样以 `GPL-3.0-only` 协议公开完整对应源码。
- **商业授权**：如果你希望在闭源/专有软件、商业应用、或 OEM 设备固件/预装方案中集成或分发 Oronix UsbBridge，且不希望承担 `GPL-3.0-only` 的开源义务，必须先获取商业授权。商务合作与商业授权请联系作者：[GitHub (@qrzbing)](https://github.com/qrzbing) 或通过 [Era-Nova/oronix](https://github.com/Era-Nova/oronix) 联系。
- **商标保留**：**Oronix** 及 **Oronix UsbBridge** 名称、图标与品牌标识不包含在 GPL-3.0 代码授权范围内；未经授权的修改版或第三方重打包发行版不得使用 Oronix 名称或图标冒充官方版本。

欢迎社区贡献，提交 Pull Request 前请先阅读 [CONTRIBUTING.md](CONTRIBUTING.md)。
