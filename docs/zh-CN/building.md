[← README](../README_zh.md) | [English](../building.md) | 简体中文

# 从源码构建与测试

Oronix UsbBridge 通过单个 [`Makefile`](../../Makefile) 在**免 Gradle、免 Android NDK** 条件下构建约 `45 KB` 的纯 Java 11 正式版 APK（`today.honkai.oronix.usbbridge`，零原生 `.so`、零 AndroidX）以及可移植 C11 Linux 命令行工具套件（`cli/oronix-usb`、`cli/oronix-usb-serial`、`cli/oronix-usb-flash`）。

---

## 构建依赖

| 目标范围 | 所需工具 |
| :--- | :--- |
| **静态架构门禁与纯 JVM 测试**（`make check-arch`、`make test`） | **JDK 11+**（`javac`、`java`）、`bash`、`awk`、`python3`、`make`——**无需 Android SDK 或 NDK** |
| **可移植 Linux CLI 构建与测试**（`make cli`、`make test-cli`） | C11 编译器（`cc` / `gcc` / `clang`）、Linux UAPI 头文件（`<linux/usbdevice_fs.h>`）与 POSIX 线程（`-pthread`） |
| **Android APK 构建与 7 项二进制门禁**（`make apk`、`make verify-apk`） | **JDK 21**（或 JDK 11+，使用 `--release 11`）、**Android SDK**（`aapt2`、`d8`、`d8.jar`、`dexdump`、`zipalign`、`apksigner`、`android.jar`）与 `python3` |
| **共享契约逐字节校验**（`make check-sync`） | 本地 `Era-Nova/oronix`（`../../wmdroid`，可通过 `WMDROID_DIR` 覆盖） |

---

## 本地构建与测试命令

```bash
# 1. 运行 5 项静态架构与 Manifest 卫生门禁
./tools/check-arch.sh

# 2. 运行独立纯 JVM 单元测试 UsbBridgeLogicTest（零 android.*、零 JUnit）
make test

# 3. 编译并运行全部 3 套 C11 CLI 测试（oronix-usb、oronix-usb-serial、oronix-usb-flash）
make test-cli

# 4. 构建、R8 裁剪、签名并校验正式包（约 45 KB -> build/oronix-usbbridge.apk）
make apk

# 4b. 构建正式包（跳过与 Oronix 主包签名比对）
make apk ORONIX_MAIN_APK=""

# 4c. 构建调试版 APK（d8 --debug，未裁剪）
make apk BUILD_TYPE=debug

# 5. 对现有 APK 重新运行 7 项二进制门禁
make verify-apk

# 6. 校验 4 个共享 Java 契约文件与 jx_vusb_proto.h 和 wmdroid 逐字节一致
make check-sync WMDROID_DIR=../../wmdroid

# 7. 清理构建产物
make clean
```

---

## 签名密钥链配置

> [!IMPORTANT]
> **同证书强校验**：`today.honkai.oronix` 与 `today.honkai.oronix.usbbridge` 在每次 Binder 事务中均校验双方唯一签名证书 SHA-256 完全一致，两包必须使用**完全相同的单一密钥**签名；严禁提交 `keystore.properties` 或 `.jks`。

[`tools/sign-apk.sh`](../../tools/sign-apk.sh) 按优先级查找密钥：
1. 显式环境变量 / Make 变量（`KEYSTORE` / `KEYSTORE_PROPERTIES`）；
2. 仓库根目录 `./keystore.properties` *（已 gitignore）*；
3. 同级 `../../wmdroid/keystore.properties` 或 `../wmdroid/keystore.properties`；
4. 自动生成的 `~/.android/debug.keystore`。

---

## 静态与二进制验证门禁

### 5 项静态门禁（`tools/check-arch.sh`）
1. 包名-目录一致性与零内部通配符导入。
2. `UsbBridgeLogic.java` 与 `test/**` 零 `android.*`、零 JUnit 纯 JVM 边界。
3. 零 AndroidX、零 `AlertDialog`、零 `Spinner`。
4. Manifest 安全卫生：`package="today.honkai.oronix.usbbridge"`、`versionCode >= 1`、`minSdk=29`/`targetSdk=35`、**0** 权限、`android.hardware.usb.host` `required="false"`、`<queries>` 仅含 `today.honkai.oronix`、加固 `<application>`、`PROTOCOL_VERSION="1"` 及 `UsbBridgeAttachActivity` 默认 `enabled="false"`、`excludeFromRecents="true"`、`noHistory="true"`。
5. `res/xml/usb_device_filter.xml` 与 `cli/jx_vusb_proto.h` 协议符号检查。

### 7 项二进制门禁（`tools/verify-apk.py`）
1. 零 `<uses-permission>` / `<permission*>` 且声明 `android.hardware.usb.host` `required=false`。
2. `UsbBridgeAttachActivity` 默认禁用（`enabled=false`）并正确绑定 `res/xml/usb_device_filter.xml`。
3. 零 `lib/` 或 `*.so` 条目、`>= 1` 个 `classes*.dex`、`0` 个 `NATIVE` DEX 方法。
4. Manifest 与 DEX 契约校验（全部 3 个导出组件 + `<init>()V`、`PROTOCOL_VERSION == 1`、冻结 Binder 描述符 `IUsbBridgeService` 与 `IUsbBridgeCallback`）。
5. DEX 纯净度校验（零 `Landroidx/`、`AlertDialog`、`Spinner` 与非白名单 `Ltoday/honkai/oronix/` 引用）。
6. APK 体积上限（正式包 `<= 102,400 B`）。
7. 单签名 SHA-256 校验（支持 `--match-signer-apk` 与 `--expected-signer-sha256`）。

---

## CI 与发版工作流

- [`.github/workflows/ci.yml`](../../.github/workflows/ci.yml)：执行 `./tools/check-arch.sh`、`make test`、`make test-cli`，并构建与校验正式版和调试版 APK。
- [`.github/workflows/release.yml`](../../.github/workflows/release.yml)：响应 `v*` 标签（含 `-` 的 `vX.Y.Z-rcN` 自动发布为 Pre-release），运行 `tools/test_gen_release_manifest.py`，构建签名正式版/调试版 APK 及 `.sha256`，生成并附带 `release-manifest.json`（`tools/gen-release-manifest.py`），正式标签自动带防降级校验推送单提交孤立分支 `release-meta`，自动提取 `CHANGELOG.md` 顶层摘要并在 Actions Step Summary 中输出旧版 `updates-v1.json` 兜底片段。
