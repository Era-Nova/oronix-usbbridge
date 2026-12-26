# Contributing to Oronix UsbBridge / 贡献指南

[English](#english) | [简体中文](#简体中文)

---

## English

Thank you for your interest in contributing to **Oronix UsbBridge**! Bug reports, security audits, documentation improvements, and pull requests are all welcome.

### License & Dual-Licensing Grant

Oronix UsbBridge is dual-licensed under the **GNU General Public License v3.0 (`GPL-3.0-only`)** and a **Commercial License**.

To keep dual licensing legally clear without restricting open-source collaboration, by submitting a pull request, patch, translation, or other contribution to this repository, you agree that:

1. **Originality / Authority**: Your contribution is your original work (or you have the legal authority and right to submit it under these terms).
2. **Open-Source License**: Your contribution is licensed under **`GPL-3.0-only`** as part of Oronix UsbBridge.
3. **Commercial Relicensing Right**: While you retain copyright ownership of your contribution, you grant the Oronix project copyright holder (`qrzbing`) a perpetual, worldwide, non-exclusive, royalty-free, irrevocable license to use, modify, distribute, and relicense your contribution under alternative licenses (including commercial licenses).

If you do not agree with these terms, please do not submit pull requests to this repository (you remain completely free to fork and publish your changes independently under `GPL-3.0-only`).

### Before Opening a PR

- Run `./tools/check-arch.sh`, `make test`, and `make test-cli` to verify all 5 static architecture/manifest hygiene gates, the standalone pure-JVM `UsbBridgeLogicTest` suite, and all 3 C11 CLI test suites (`oronix-usb`, `oronix-usb-serial`, `oronix-usb-flash`) pass.
- Run `make apk` (or `make apk ORONIX_MAIN_APK=""` if no sibling Oronix APK is built) to verify R8 compilation, packaging, signing, and all 7 binary gates in `tools/verify-apk.py` pass.
- If your change touches any of the 4 vendored Java contract files (`CompanionPackageVerifier.java`, `UsbBridgeLogic.java`, `UsbBridgeProtocol.java`, `UsbBridgeVerifier.java`) or `cli/jx_vusb_proto.h`, run `make check-sync` against a `wmdroid` checkout and keep IPC v1 wire compatibility intact.
- See [AGENTS.md](AGENTS.md) for non-negotiable engineering redlines and [docs/security-and-protocol.md](docs/security-and-protocol.md) for the frozen IPC v1 and `VUSB_CTL_MAGIC` specifications.

---

## 简体中文

感谢你关注并参与 **Oronix UsbBridge**！欢迎提交 Issue、安全审计建议、文档改进与代码 Pull Request。

### 贡献授权与双协议声明

Oronix UsbBridge 采用 **`GPL-3.0-only` 与商业双授权**。

为了在保持开源协作的同时确保双授权的法律清晰性，向本仓库提交 Pull Request、补丁、翻译或其他贡献即表示你确认并同意：

1. **原创性与授权资格**：所提交的贡献为你本人原创作品，或你已依法取得按本条款提交该贡献的完整授权。
2. **开源许可**：你的贡献将作为 Oronix UsbBridge 的一部分以 **`GPL-3.0-only`** 协议发布。
3. **商业再许可权**：你仍保留自己贡献代码的著作权，但同时授予 Oronix 项目版权人（`qrzbing`）一项永久的、全球范围的、非排他的、免费的、不可撤销的许可，允许项目方在其他协议（包括商业授权协议）下使用、修改、分发和再许可你的贡献。

如果你不同意上述条款，请不要向本仓库提交 Pull Request（你仍然可以完全自由地遵循 `GPL-3.0-only` Fork 并独立发布你的修改）。

### 提交 PR 前请自检

- 运行 `./tools/check-arch.sh`、`make test` 与 `make test-cli`，确认 5 项静态架构与 Manifest 卫生门禁、纯 JVM 单元测试 `UsbBridgeLogicTest` 及全部 3 套 C11 CLI 单元测试（`oronix-usb`、`oronix-usb-serial`、`oronix-usb-flash`）全部通过；
- 运行 `make apk`（若本机未构建同级 Oronix 主包，可执行 `make apk ORONIX_MAIN_APK=""`），确认 R8 编译、打包、签名及 `tools/verify-apk.py` 全部 7 项二进制门禁通过；
- 若修改了 4 个共享 Java 契约文件（`CompanionPackageVerifier.java`、`UsbBridgeLogic.java`、`UsbBridgeProtocol.java`、`UsbBridgeVerifier.java`）或 `cli/jx_vusb_proto.h`，请结合 `wmdroid` 仓库运行 `make check-sync`，并确保不破坏冻结的 IPC v1 线缆兼容性；
- 工程架构红线见 [AGENTS.md](AGENTS.md)，冻结协议规范见 [docs/zh-CN/security-and-protocol.md](docs/zh-CN/security-and-protocol.md)。
