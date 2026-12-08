# 贡献

[English](CONTRIBUTING.md) | 简体中文

## 构建与格式化

改代码或构建前先跑下面这条。它会配置工程，以 ASan/UBSan 与 clang-tidy 编译，并运行 ctest：

```bash
cmake --workflow --preset debug
```

格式化 C++ 源文件，再用与 CI 相同的方式检查：

```bash
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format -i
git ls-files -- '*.cpp' '*.hpp' | xargs -r clang-format --dry-run --Werror
```

`atk-cli --version` 打印的是 CMake 工程版本，当前为 0.1.0。[`docs/SPEC.md`](docs/SPEC.md) 里的 v1.7.x 是规格修订号，不是发布标签。可再分发的构建使用 `release` 预设。`maxperf` 预设带有 `-march=native`，该二进制只能在编译它的那台 CPU 上运行。

## 设备安全

不要下发 bootloader、固件升级或 MCU 重启操作码 `0x80` 与 `0x82`–`0x86`，测试中也不要。这是 SPEC REQ-PROTO-07。

## 不要提交

- `reference/`：在本地克隆 SPEC 锁定的上游 commit，命令见 README
- `tests/replay/fixtures/raw/`：原始抓包不入库，只提交提取后的 `.frames`

## 缺陷报告

设备故障需要型号、MCU/FPGA 版本、内核、libusb 版本、USB 路径、执行的命令，以及 `--json` 输出。GitHub 的缺陷报告模板会收集这些字段。
