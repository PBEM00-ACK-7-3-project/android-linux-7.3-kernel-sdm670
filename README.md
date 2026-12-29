# OPPO R17 · SDM670 内核

这是 OPPO R17（PBEM00）的 arm64 内核移植树。开发使用 `android18-7.3-lts`，对照上游时使用 [`android18-7.3-lts-pure`](https://github.com/PBEM00-ACK-7-3-project/android-linux-7.3-kernel-sdm670/tree/android18-7.3-lts-pure)。分支名中的 `android18` 指 ACK 基线；配套的 Android 用户空间目标是 LineageOS 24.0（Android 17）。

## 先定位改动

- [gki_defconfig](arch/arm64/configs/gki_defconfig) 是配置入口。最终启用的选项以构建生成的 `.config` 为准。
- [SoC 基础设备树](arch/arm64/boot/dts/qcom/pbem00/sdm670-oppo-pbem00-soc.dts) 与 [板级叠加层](arch/arm64/boot/dts/qcom/pbem00/sdm670-oppo-pbem00-overlay.dtso) 分别生成 DTB 和 DTBO。[同目录](arch/arm64/boot/dts/qcom/pbem00/) 下的 `.dtsi` 按显示、触控、充电、音频和 USB 等功能拆分。
- 驱动修改还需核对绑定、对应的配置项和模块依赖。Android 服务和产品配置在 [设备仓](https://github.com/PBEM00-ACK-7-3-project/android_device_oppo_PBEM00) 维护。

## USB 与 Type-C

PBEM00 使用 [`qcom_pmic_typec_port_smb2.c`](drivers/usb/typec/tcpm/qcom/qcom_pmic_typec_port_smb2.c) 驱动 PM660 的 SMB2 Type-C 寄存器，不能套用 SMB5 的角色与状态位。TCPM 负责数据角色和 VBUS；已连接且方向不变的 `set_cc()` 原地更新角色命令，不能把 PD 启动时的重复 Rp 设置变成一次拔插。全新的检测周期和真正的方向切换仍保留硬件 idle/restart 序列，普通 Rd/Open 作为合法状态解析。

[`gki_defconfig`](arch/arm64/configs/gki_defconfig) 启用 `CONFIG_USB_CONFIGFS_RNDIS`，与已有的 NCM、MIDI 和 FunctionFS 配套，供 Android 17 的 [TCPM / ConfigFS AIDL 服务](https://github.com/PBEM00-ACK-7-3-project/android_device_oppo_PBEM00/tree/lineage-24.0/usb) 使用。Gadget 用途和 OTG 存储规则在设备仓维护；不要通过常供电或绕开过流保护修补角色切换问题。

## 准备工具链

使用 x86-64 Linux，在支持符号链接、大小写和可执行位的文件系统上构建。WSL 2 用户建议把源码和工具链放在 Linux 家目录。宿主需要 GNU make、C/C++ 构建工具、Python 3、bc、bison、flex、pkg-config、OpenSSL 和 ELF 开发库等。

[版本常量](bazel/constants.scl) 给出工具链版本；[顶层 Makefile](Makefile) 用 `override` 指定实际路径。默认根目录是 `$HOME/prebuilts`，也可以导出 `K73_PREBUILTS` 指向另一处**绝对路径**。只修改系统 `PATH` 或传 `LLVM=1` 不会替换这些工具。

| 相对 `K73_PREBUILTS` 的路径 | 要求 |
| --- | --- |
| `clang/host/linux-x86/clang-r596125/` | [Android LLVM r596125](https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86/+/24f6725679e2ceb056644b5529dd1d9ee6c470a9/clang-r596125/)，保留 `bin/` 和 `lib/libclang.so` |
| `rust-toolchain/linux-x86/1.98.1.p1/` | [Android Rust，构建 16912885](https://android.googlesource.com/platform/prebuilts/rust-toolchain/linux-x86/+/5d569fbd64a5319fa0bb0ed5293ec059060865fe/1.98.1.p1/)，包括 Cargo 和 Rust 标准库源码 |
| `bindgen/clang22/bin/bindgen` | 用上面这套 Cargo 和 libclang 构建的 `bindgen-cli 0.73.2` |
| `pahole/pahole` | 用于生成 BTF。Ubuntu 26.04 上使用 `pahole` 1.31（软件包 `pahole`） |

本配置下，`pahole` 1.25 处理 `vmlinux` 时会报 `Reached the limit of per-CPU variables: 4096`。即使退出码是 0，它也可能没有生成 `.BTF.1`，导致下一步 `resolve_btfids` 找不到文件。请使用支持该规模的版本，保留内核和模块的 BTF。若已安装 Ubuntu 26.04 的 `pahole`，可按以下方式接入；`ln` 不会覆盖已有文件：

```sh
p=${K73_PREBUILTS:-"$HOME/prebuilts"}
/usr/bin/pahole --version
mkdir -p "$p/pahole"
ln -sT /usr/bin/pahole "$p/pahole/pahole"
```

准备好 LLVM、Rust 和 pahole 后，首次安装 bindgen。以下环境变量只在子 shell 中生效：

```sh
(
  set -eu
  p=${K73_PREBUILTS:-"$HOME/prebuilts"}
  llvm="$p/clang/host/linux-x86/clang-r596125"
  rust="$p/rust-toolchain/linux-x86/1.98.1.p1"
  export PATH="$rust/bin:$llvm/bin:$PATH" LIBCLANG_PATH="$llvm/lib"
  clang --version
  rustc -Vv
  "$p/pahole/pahole" --version
  cargo install --locked --version '=0.73.2' --root "$p/bindgen/clang22" bindgen-cli
)
```

## 在源码树内构建

在干净检出的内核仓根目录运行，不要传 `O=out` 或设置 `KBUILD_OUTPUT`。已有自定义 `.config` 时先备份，`gki_defconfig` 会重新生成配置。

注意宿主的 **Zstd 调试信息支持**。本分支启用了 `CONFIG_DEBUG_INFO_COMPRESSED_ZSTD`，`gendwarfksyms` 和 `pahole` 使用的 `libdw`、`libelf` 都要能读取这种格式。Ubuntu 22.04 自带的 elfutils 0.186 会在 `rust/core.o` 报 `dwarf_get_units failed: no debugging information?`。若将启用 Zstd 的 elfutils 0.192 单独安装到 `$HOME/prebuilts/host/elfutils-0.192`，可在专用构建终端设置 `export LD_LIBRARY_PATH="$HOME/prebuilts/host/elfutils-0.192/lib"`，无需替换系统库或关闭符号版本检查。

```sh
make ARCH=arm64 LLVM=1 rustavailable
make ARCH=arm64 LLVM=1 gki_defconfig
grep -E '^CONFIG_(ARCH_QCOM|RUST|RUST_INLINE_HELPERS|MODULES|MODVERSIONS|DEBUG_INFO_BTF)=y$' .config
make ARCH=arm64 LLVM=1 -j"${JOBS:-4}" Image.gz dtbs modules
make -s ARCH=arm64 LLVM=1 kernelrelease
```

若 `rustavailable` 失败，先核对构建号、`libclang.so` 和 `rust-src`，不要用系统 Clang 混编。内存有限时可降低 `JOBS`。如果只改了硬件描述，生成配置后可以先单独构建本机型的两个目标：

```sh
make ARCH=arm64 LLVM=1 -j4 qcom/pbem00/sdm670-oppo-pbem00-soc.dtb \
  qcom/pbem00/sdm670-oppo-pbem00-overlay.dtbo
```

## 交付给 Android 侧

| 这次构建的输出 | 用途 |
| --- | --- |
| `arch/arm64/boot/Image.gz` | [预编译仓](https://github.com/PBEM00-ACK-7-3-project/sdm670-kernel-prebuilts) 的 `Image.gz` |
| `arch/arm64/boot/dts/qcom/pbem00/sdm670-oppo-pbem00-soc.dtb` | 同仓的 `dtbs/soc.dtb` |
| `arch/arm64/boot/dts/qcom/pbem00/sdm670-oppo-pbem00-overlay.dtbo` | 板级叠加层，单独核对打包方式，不替代基础 DTB |
| `*.ko` 与 `Module.symvers` | 按同批内核版本与符号信息核验模块，避免与旧批次混配 |

请记录源码提交、工作树状态、最终 `.config`、工具链构建号和产物摘要。生成这些文件并不等于已经完成 `boot.img` 装配或实机验收。

Linux 许可见 [COPYING](COPYING)，各文件保留原有 SPDX 标识及版权声明。通用内核文档入口见 [上游 README](README)。
