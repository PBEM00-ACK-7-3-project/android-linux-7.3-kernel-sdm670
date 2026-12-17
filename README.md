# PBEM00（OPPO R17）7.3 内核移植

本仓是 Android Common Kernel `android18-7.3-lts`（Linux 7.3.1）的 PBEM00 移植树，目标设备为 OPPO R17（PBEM00，Snapdragon 670 / SDM670 + PM660/PM660A）。

## 分支

| 分支 | 说明 |
|---|---|
| `android18-7.3-lts` | 移植分支，包含 PBEM00 设备树、板级驱动与 `gki_defconfig` 改动 |
| `android18-7.3-lts-pure` | 上游基线分支，不包含 PBEM00 移植改动 |

## 移植内容

- 设备树位于 `arch/arm64/boot/dts/qcom/pbem00/`，其中 `dtsinclude/` 提供 CLO dt-bindings 头文件，构建时优先于主线同名头文件。
  - `sdm670-oppo-pbem00-soc.dtb`：SoC 基础设备树，作为启动设备树使用。
  - `sdm670-oppo-pbem00-overlay.dtbo`：板级叠加层，由 ABL 在启动时匹配并叠加到基础设备树上。
- 内核配置入口为 `arch/arm64/configs/gki_defconfig`。
- 树内驱动包含 PBEM00 平台适配，涉及电源与充电（SMBX、BQ27411、RRADC）、触控（RMI4）、音频（WCD934x、Q6 DSP、SLIMBUS/NGD、AK4376/TFA98xx）、蓝牙（WCN3990 HCI/BTFM）、显示与 GPU、USB（DWC3）、QRTR/QMI/PDR 及远端处理器启动等子系统。

## 工具链

工具链版本以 `bazel/constants.scl` 为准：clang `r596125`、rustc `1.98.1.p1`。需要与上述版本一致的 AOSP 预编译 LLVM 与 Rust 工具链（`prebuilts/clang/host/linux-x86/clang-r596125`、`prebuilts/rust/linux-x86/1.98.1.p1`）、针对同版 libclang 构建的 bindgen-cli `0.73.2`，以及生成 BTF 所需的 `pahole`（1.25）。系统 clang 不在支持范围内。

## 构建

```sh
AOSP=/path/to/android-source
export PATH="$AOSP/prebuilts/clang/host/linux-x86/clang-r596125/bin:$PATH"
export RUSTC="$AOSP/prebuilts/rust/linux-x86/1.98.1.p1/bin/rustc"
export BINDGEN="<bindgen-cli-0.73.2>"
export PAHOLE="<pahole-1.25>"

make ARCH=arm64 LLVM=1 gki_defconfig
make ARCH=arm64 LLVM=1 -j"$(nproc)" Image.gz dtbs
```

构建产物：

- `arch/arm64/boot/Image.gz`
- `arch/arm64/boot/dts/qcom/pbem00/sdm670-oppo-pbem00-soc.dtb`
- `arch/arm64/boot/dts/qcom/pbem00/sdm670-oppo-pbem00-overlay.dtbo`

配置为模块的驱动通过 `modules` 目标构建，可使用 `modules_install` 配合 `INSTALL_MOD_PATH` 安装到指定目录。

## 与 LineageOS 设备树的关系

PBEM00 的 LineageOS 24.0 设备树（[android_device_oppo_PBEM00](https://github.com/PBEM00-ACK-7-3-project/android_device_oppo_PBEM00)）通过预编译仓 [sdm670-kernel-prebuilts](https://github.com/PBEM00-ACK-7-3-project/sdm670-kernel-prebuilts) 使用本树的内核与设备树产物：

- `Image.gz`
- `dtbs/soc.dtb`（即 `sdm670-oppo-pbem00-soc.dtb`）

修改内核或设备树后需同步更新该预编译仓。

## 许可

本仓代码以根目录 `COPYING` 所列许可（GPL-2.0）为准，各文件与第三方组件保留原有许可与版权声明。
