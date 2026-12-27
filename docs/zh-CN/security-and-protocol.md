[← README](../README_zh.md) | [English](../security-and-protocol.md) | 简体中文

# 安全架构与冻结线缆协议规范（v1）

Oronix UsbBridge（`today.honkai.oronix.usbbridge`）围绕 **Linux 内核 UID 物理隔离**、**读取 Parcel 前双向单签名鉴权**、**零滞留 USB 文件描述符移交** 以及与 [Oronix](https://github.com/Era-Nova/oronix)（`today.honkai.oronix`）共享的三套冻结 v1 协议（Binder IPC v1、`VUSB_CTL_MAGIC` `"USB1"` 与 `VTTY_MAGIC` `"TTY1"`）设计。

---

## 1. 进程隔离与 Manifest 安全加固

```mermaid
flowchart LR
    subgraph Guest["Linux 容器 (janux)"]
        CLI["oronix-usb / libusb / esptool / openocd"]
    end

    subgraph Host["today.honkai.oronix (Linux UID A)"]
        Server["UsbServer (SOCK_SEQPACKET + SCM_RIGHTS)"]
        Client["UsbBridgeClient"]
        Server <--> Client
    end

    subgraph Companion["today.honkai.oronix.usbbridge (Linux UID B · 零权限)"]
        IPC["UsbBridgeIpcService (ServiceStub)"]
        Hub["UsbBridgeHub (叶互斥锁 + 本地策略上限 + 缓存)"]
        Setup["UsbBridgeSetupActivity (本地策略与授权界面)"]
        Attach["UsbBridgeAttachActivity (默认 enabled=false)"]
        IPC <--> Hub
        Setup --> Hub
        Attach --> Hub
    end

    CLI -- "VUSB_CTL_MAGIC ('USB1') /run/user/0/usb.sock" --> Server
    Client -- "IUsbBridgeService (双向单签名校验)" --> IPC
    Hub -- "IUsbBridgeCallback (FLAG_ONEWAY)" --> Client
```

### 静态与产物门禁不变量

由 [`tools/check-arch.sh`](../../tools/check-arch.sh) 与 [`tools/verify-apk.py`](../../tools/verify-apk.py) 双重强制校验：

- **零 Android 权限**：`AndroidManifest.xml` 声明 **0** 个 `<uses-permission>`、`<uses-permission-sdk-23>` 或 `<permission*>`（零 `INTERNET`、零存储、零定位），仅声明 `<uses-feature android:name="android.hardware.usb.host" android:required="false" />`。
- **默认关闭的插入接管器**：`UsbBridgeAttachActivity` 声明 `android:enabled="false"`、`android:excludeFromRecents="true"`、`android:noHistory="true"` 并绑定 `@xml/usb_device_filter`，安装伴生包绝不抢占其他应用的 USB 插入弹窗。
- **加固 `<application>` 与协议元数据**：`allowBackup="false"`、`fullBackupContent="false"`、`extractNativeLibs="false"`、`usesCleartextTraffic="false"`、`<queries>` 仅包含 `today.honkai.oronix`，并声明 `today.honkai.oronix.usbbridge.PROTOCOL_VERSION = 1`。
- **零原生 `.so`、零 AndroidX 与静态 CLI 资产门禁**：APK 中 **0** 个 `lib/` 或 `*.so` 条目、**0** 个 `NATIVE` DEX 方法、**0** 个 `Landroidx/` / `AlertDialog` / `Spinner` 引用；随包附带静态 `aarch64-linux-musl` 多合一资产 `assets/bin/arm64-v8a/oronix-usb-tools`（DEFLATE 压缩，由门禁 6 严格校验 `ELF64 LE EM_AARCH64`、`0 PT_INTERP` 与 `0 DT_NEEDED`；伴生 APK 自身绝不执行该资产，且已移除旧 APK 体积上限）。

---

## 2. 双向单签名与独占 UID 鉴权

`UsbBridgeProtocol.ServiceStub.onTransact()` 与 `CallbackStub.onTransact()` 均在**读取任何 Parcel 字节之前**调用 `isCallerAuthorized(Binder.getCallingUid())`，未授权调用立即抛出 `SecurityException`。

底层通过共享 `CompanionPackageVerifier`（由 `UsbBridgeVerifier` 封装）执行：

1. 所有 `PackageManager` 查询使用 `Binder.clearCallingIdentity()` / `restoreCallingIdentity()` 隔离调用者身份。
2. 多用户 / 工作资料安全的 Application UID 检查：`uid >= FIRST_APPLICATION_UID && (uid % 100_000) >= FIRST_APPLICATION_UID && uid != Process.myUid()`。
3. 强制独占单包 UID（`getPackagesForUid(uid).length == 1` 且精确匹配对端包名）。
4. 同时校验 `checkSignatures() == SIGNATURE_MATCH`、显式拒绝多签名 APK（`hasMultipleSigners()`），并以 `MessageDigest.isEqual()` 常量时间比对单签名证书 SHA-256。

---

## 3. 运行时安全、并发与文件描述符所有权

- **伴侣侧策略上限**：`UsbBridgeHub` 在私有 `usbbridge_prefs` 中持久化策略（`POLICY_OFF = 0`、`POLICY_ASK = 1` *默认*、`POLICY_ALLOW_ATTACH = 2`），仅能通过本地 `UsbBridgeSetupActivity` 调整。处于 `POLICY_OFF` 时所有 Binder 请求均 fail closed（并在 `openDeviceIpc()` 返回前复检以消除 TOCTOU）。
- **API 29+ 序列号防护与 API 31+/33+ 广播加固**：
  - 未获得 `UsbManager.hasPermission(dev)` 时绝不调用 `UsbDevice.getSerialNumber()`，并完整捕获 `SecurityException`。
  - 权限回调广播（`today.honkai.oronix.usbbridge.USB_PERMISSION`）在 API 33+ 使用 `Context.RECEIVER_NOT_EXPORTED` 注册，API 31+ 使用显式包名 `Intent` + `PendingIntent.FLAG_MUTABLE`，收到回调时再次用 `usbManager.hasPermission(dev)` 核实。
- **零滞留 USB FD**：
  - `openDeviceIpc()` 调用 `usbManager.openDevice(dev)` 后立即通过 `ParcelFileDescriptor.fromFd(conn.getFileDescriptor())` 复制 FD 并在 `finally` 中关闭 `UsbDeviceConnection`。
  - `ServiceStub` 使用 `Parcelable.PARCELABLE_WRITE_RETURN_VALUE` 写入 `reply` 并在 `finally` 中幂等关闭 `pfd`；`ServiceProxy` 直接使用 `ParcelFileDescriptor.CREATOR.createFromParcel(reply)`（零通用 `readParcelable()` 反序列化风险）。
- **严格叶互斥锁**：`UsbBridgeHub.lock` 绝不跨越 Binder IPC、`UsbManager`、`PackageManager`、`BroadcastReceiver` 注册或 `SharedPreferences` I/O。

---

## 4. 冻结 Binder IPC v1 线缆协议（`UsbBridgeProtocol`）

| 常量 | 值 |
| :--- | :--- |
| `PROTOCOL_VERSION` | `1`（`today.honkai.oronix.usbbridge.PROTOCOL_VERSION`） |
| `SERVICE_DESCRIPTOR` | `"today.honkai.oronix.usb.IUsbBridgeService"` |
| `CALLBACK_DESCRIPTOR` | `"today.honkai.oronix.usb.IUsbBridgeCallback"` |

### `IUsbBridgeService`（宿主 → 伴侣）

| 事务 | 编号 | 模式 | 请求载荷 *（interface token 之后）* | 返回载荷 |
| :--- | :--- | :--- | :--- | :--- |
| `TX_GET_STATUS` | `FIRST_CALL_TRANSACTION + 0` (`1`) | 同步 | *（无）* | `noException`, `int32 protocolVersion`, `int32 statusFlags` |
| `TX_REGISTER_SESSION` | `FIRST_CALL_TRANSACTION + 1` (`2`) | 同步 | `int32 clientProtocolVersion`, `IBinder callbackBinder` | `noException`, `int32 protocolVersion`, `int32 sessionToken`, `int32 statusFlags` |
| `TX_UNREGISTER_SESSION` | `FIRST_CALL_TRANSACTION + 2` (`3`) | `FLAG_ONEWAY` | `int32 sessionToken` | *（无）* |
| `TX_LIST_DEVICES` | `FIRST_CALL_TRANSACTION + 3` (`4`) | 同步 | `int32 sessionToken` | `noException`, `int32 statusFlags`, `int32 count (0..32)`, `count * 设备基础记录` |
| `TX_REQUEST_PERMISSION` | `FIRST_CALL_TRANSACTION + 4` (`5`) | 同步 | `int32 sessionToken`, `int32 busNum`, `int32 devNum` | `noException`, `int32 permResult` |
| `TX_OPEN_DEVICE` | `FIRST_CALL_TRANSACTION + 5` (`6`) | 同步 | `int32 sessionToken`, `int32 busNum`, `int32 devNum`, `int32 openFlags` | `noException`, `int32 openResult`, `int32 hasFd (0\|1)`, 可选 `ParcelFileDescriptor` |

### `IUsbBridgeCallback`（伴侣 → 宿主）

| 事务 | 编号 | 模式 | 请求载荷 *（interface token 之后）* |
| :--- | :--- | :--- | :--- |
| `TX_CB_STATE_CHANGED` | `FIRST_CALL_TRANSACTION + 0` (`1`) | `FLAG_ONEWAY` | `int32 sessionToken`, `int32 statusFlags` |
| `TX_CB_DEVICES_CHANGED` | `FIRST_CALL_TRANSACTION + 1` (`2`) | `FLAG_ONEWAY` | `int32 sessionToken`, `int32 statusFlags`, `int32 reasonCode` |
| `TX_CB_PERMISSION_RESULT` | `FIRST_CALL_TRANSACTION + 2` (`3`) | `FLAG_ONEWAY` | `int32 sessionToken`, `int32 busNum`, `int32 devNum`, `int32 granted (0\|1)` |

### `statusFlags` 位域定义

| 位范围 | 掩码 | 常量 | 含义 |
| ---: | :--- | :--- | :--- |
| `0` | `0x000001` | `STATUS_USB_HOST_SUPPORTED` | 设备支持 Android USB Host |
| `1` | `0x000002` | `STATUS_SERVICE_READY` | `UsbManager` 就绪 |
| `2` | `0x000004` | `STATUS_ATTACH_HANDLER_ENABLED` | 可选 `UsbBridgeAttachActivity` 已启用 |
| `8..9` | `0x000300` | `STATUS_POLICY_MASK` (`<< 8`) | 伴侣本地策略（`0=OFF`、`1=ASK`、`2=ALLOW_ATTACH`） |
| `16..21` | `0x3F0000` | `STATUS_ATTACHED_COUNT_MASK` (`<< 16`) | 当前连接设备数（`0..32`） |

---

## 5. 冻结原生 Unix Socket 协议（`cli/jx_vusb_proto.h`）

用于容器内 `cli/oronix-usb.c`（及 `janux/src/jx_vusb.c`）与 Oronix 宿主 `UsbServer` 之间经 `AF_UNIX` `SOCK_SEQPACKET`（默认路径 `/run/user/0/usb.sock`）通信：

- `VUSB_CTL_MAGIC = 0x55534231U`（`"USB1"`）、`VUSB_PROTO_VER = 1U`、`VUSB_MAX_PAYLOAD_LEN = 16384U`、`VUSB_MAX_UEVENT_LEN = 4096U`。
- 操作码：`VUSB_OP_OPEN (1)`、`VUSB_OP_LIST (2)`、`VUSB_OP_REQ_PERM (3)`、`VUSB_OP_STATUS (4)`、`VUSB_OP_SUBSCRIBE_UEVENT (5)`（保持 `SOCK_SEQPACKET` 连接以接收非阻塞 NUL 分隔内核 uevent 数据报，长度 `<= VUSB_MAX_UEVENT_LEN`）。
- 请求帧（`struct vusb_ctl_req`，16 B）：`magic`、`version`、`op`、`bus (1..127)`、`dev (1..127)`、`flags`。
- 响应帧（`struct vusb_ctl_resp`，16 B + 可选 UTF-8 载荷 + `VUSB_RESP_F_HAS_FD` 时随附 `SCM_RIGHTS` FD）：`magic`、`version`、`flags`、`err`（`0` 或负 Linux errno）、`payload_len`。
- 字符设备次设备号公式：`((bus - 1) * 128) + (dev - 1)`，主设备号固定为 `189`（`USB_CHAR_MAJOR`）。

---

## 6. 冻结虚拟串口协议（`cli/jx_vtty_proto.h`）与独立用户态 USB 工具

- **冻结 `VTTY_MAGIC`（`"TTY1"`）v1 线缆协议（`cli/jx_vtty_proto.h`）**：
  - 与 `wmdroid/janux/include/jx_vtty_proto.h` 保持逐字节同步（`make check-sync`）。
  - 容器内标准挂载目录 `/run/oronix/vtty`，提供 `data`（`SOCK_STREAM`，建连先同步返回 8 字节 `struct vtty_open_ack`，客户端绑定抽象命名空间地址 `\0oxtt:<a|u><idx><r|w>:<16-hex-cookie>`）与 `ctl`（`SOCK_SEQPACKET`，传输 40 字节 `struct vtty_ctl_req` / 16 字节 `struct vtty_ctl_resp`，覆盖 Linux LP64 `TCGETS`/`TCSETS*`/`TCGETS2`/`TCSETS*2`/`TIOCM*`/`TIOCOUTQ`/`TCSBRK`/`TCFLSH`/`TIOCSBRK`/`TIOCCBRK`/`TIOCEXCL`/`TIOCNXCL` 与 `VTTY_CMD_FLOCK`）。
- **`oronix-usb-serial`（`cli/oronix-usb-serial.c`）与 `--vtty-daemon`（`cli/vtty_daemon.c`）**：
  - 5 类串口芯片协议、描述符解析与传输定义收敛于 `cli/usb_serial_internal.h`；支持 CDC-ACM（含 WCH CH343 `1a86:55d3` / CH9102 `1a86:55d4` 优先 CDC 并支持 CH340 回退）、WCH CH340/CH341、Silicon Labs CP210x、FTDI（按包剥离 2 字节状态头）与 Prolific PL2303/PL2303G。
  - **默认回环绑定防暴露**：`--rfc2217 [host:]port` 默认绑定 `127.0.0.1`，未显式传入 `--allow-non-loopback` 时严格拒绝任何非回环地址（如 `0.0.0.0`、`[::]`、局域网 IP）；子协商缓冲硬上限 64 字节防 DoS，双向完整执行 `IAC (0xFF)` 转义。
  - **`--vtty-daemon` 运行时加固（`cli/vtty_daemon.c`）**：
    - 单线程异步 URB 引擎，枚举期间绝不打开 `usbfs`，仅在首个客户端打开端口时惰性声明串口接口（不触碰 ESP32-S3 JTAG 等非串口接口），并提供 10 秒拔出槽位宽限保留。
    - **真实截止时间 `poll()` 休眠**：精确计算 `next_rescan_ms`、`next_uevent_retry_ms`、活跃 `PEND_*` 控制超时与 `SLOT_RESERVED` `grace_until_ms` 中最早截止时间（上限 60 秒），彻底消除空闲 20 Hz 轮询唤醒。
    - **按需 `dev-view` 与真实 `/dev` 快照**：0 个活跃虚拟串口时不创建 `<vttyDir>/dev-view`（让 `janux` 直接回退至宿主真实 `/dev`）；在 `0 → >0` 时先于临时目录 `dev-view.tmp` 对真实 `/dev` 做最佳努力快照并叠加 SELinux 安全探测（`input`、`bus`、`dri`、`hidraw0..15`）与基线节点后原子 `rename`，当最后一个端口拔出归零时原子移除 `dev-view`。
    - **独占 `.lock` 与 inode 守卫清理**：启动前先对 `<vttyDir>/.lock` 获取非阻塞排他 `flock(LOCK_EX | LOCK_NB)`，冲突时立即退出且不触碰 `<vttyDir>`；绑定 `ctl`/`data` 后记录 `(st_dev, st_ino)`，退出清理前校验 inode 归属，避免旧进程退出误删新守护进程套接字与目录。
- **`oronix-usb-flash`（`cli/oronix-usb-flash.c`）**：
  - 实现 USB Mass Storage SCSI Bulk-Only Transport（`class=0x08, subclass=0x06, protocol=0x50`），对 31 字节 CBW（`USBC`）与 13 字节 CSW（`USBS`）执行签名、Tag、状态与 residue 强校验，并在 STALL 或 Phase Error 时执行 `USBDEVFS_CLEAR_HALT` 与 BOT Reset Recovery。
  - **防误擦写安全闸门**：默认运行只读 `--info`（退出时尝试 `--reattach`）；`--write` 必须显式指定 `--yes-overwrite-device`，拒绝空文件、非常规文件与超容量镜像（无溢出 `uint64_t` LBA 边界校验），以 64 KiB 分块自动选择 `WRITE(10)`/`WRITE(16)`，写入后执行 `SYNCHRONIZE CACHE (10)` 并支持逐字节 `--verify` 回读校验。
- **静态多合一二进制（`cli/oronix_usb_tools_main.c`）**：
  - 将 `oronix-usb`、`oronix-usb-serial`（含 `vtty_daemon.c`）与 `oronix-usb-flash` 合并为 `assets/bin/arm64-v8a/oronix-usb-tools`，支持按 `basename(argv[0])` 符号链接或子命令分发。
