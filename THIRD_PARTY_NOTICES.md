# Third-Party Notices

依赖登记（SPEC REQ-LIC-02）。新增依赖前须先在 `docs/SPEC.md` REQ-ARCH-03 中登记。

| 组件 | 用途 | 版本 | 许可证 | 引入方式 | 引入阶段 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| ATK-Logic（alientek-openedv/atk-logic） | 协议逻辑翻译来源（不链接、不分发其源码） | commit `0dff562` | GPL-3.0 | 参考翻译 | Gate 0 |
| libusb-1.0 | USB 访问（`src/hal/usb`） | ≥ 1.0.16（需 `libusb_set_auto_detach_kernel_driver`、`libusb_get_port_numbers`；开发机 1.0.30） | LGPL-2.1-or-later | 系统包，动态链接 | Gate 1 |
| sigrok-cli | 仅测试期外部工具（不链接、不随产物分发）：`tests/sigrok/test_sigrok_roundtrip` 读回/解码验证与 Gate 3 HIL 导出链比对（G3-5） | 0.7.2 | GPL-3.0-or-later | 系统包，仅 PATH 调用；未安装时相关测试 SKIP，不影响构建与运行 | Gate 3 |

构建期工具（不随产物分发）：CMake、Ninja、clang-tidy、clang-format。
