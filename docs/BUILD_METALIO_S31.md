<!-- SPDX-FileCopyrightText: 2026 YIYO-Designer -->
<!-- SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0 -->

# Metalio S31 构建指南

## 环境

- ESP-IDF `v6.1`（使用其他版本可能导致依赖锁文件或芯片驱动不兼容）。
- Python 和 CMake/Ninja 由 ESP-IDF 环境提供。
- 本机 Windows 开发优先使用 ESP-IDF PowerShell；Linux/macOS 可 source ESP-IDF 的 `export.sh`。

## 构建

在仓库根目录、ESP-IDF 环境已启用时执行：

```bash
python tools/build_firmware.py --board metalio47 --idf-metalio47 "$IDF_PATH" --python "$(command -v python)" --output build/boards --s31-pie --s31-text-ripple --s31-reader-panel37
```

Windows PowerShell 示例（请把 IDF 路径替换为本机 v6.1 安装目录）：

```powershell
python tools/build_firmware.py --board metalio47 --idf-metalio47 $env:IDF_PATH --python (Get-Command python).Source --output build/boards --s31-pie --s31-text-ripple --s31-reader-panel37
```

构建脚本负责选取板级源文件、调用 ESP-IDF 并验证输出包。实际产物路径以脚本末尾报告为准；临时中间文件保存在 `build/`。不要将本地构建目录或烧写包提交到源码仓库。

## 验证微信读书模块

从仓库根目录运行以下两项检查。第一项检查源码中的调用关系。第二项需要支持 C11 的主机编译器，以及上述构建下载的 cJSON 和 zlib 源码。

```sh
python tools/weread_contract_test.py
python tools/weread_host_test.py
```

默认从 `build/boards/metalio47/source/managed_components` 读取依赖。使用其他构建目录时，可将 `WR_MANAGED` 设为对应的依赖目录。主机编译器默认使用 `cc`，可将 `CC` 设置为 Clang、GCC 或 Zig 可执行文件的路径。主机测试会创建并清理临时目录，不需要串口或真实账号。

## CI

`.github/workflows/build.yml` 包含板级构建和主机侧回归检查。推送到 GitHub 后可在仓库 **Actions** 页面查看结果。发布固件前仍需对目标设备型号、镜像分区布局和校验值做独立确认。

## 设备烧写

本配置生成的应用镜像为 `build/boards/packages/metalio47/firmware.bin`。升级前核对板型、分区表与活动应用槽，备份原应用。保留账户和设置时只更新匹配的应用分区。不要把应用镜像写入全闪存起始地址。历史全闪存镜像会覆盖 NVS 和分区表。

排查异常时请使用同一次构建的 ELF。清理 `build/` 前先将需要保留的设备备份移到独立目录，避免随构建缓存一起删除。
