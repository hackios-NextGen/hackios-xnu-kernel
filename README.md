# hackios-xnu-kernel（REDMI K100 移植分支 `k100`）

本仓库是 [HackiOS K100 移植](https://github.com/hackios-NextGen/hackios-redmi-k90-annibale)的内核部分：XNU 12377 的补丁与驱动、驻留 loader、loader 镜像的装配脚本、ath12k 的 LinuxKPI 层，以及 iOS 26 的 Metal 驱动。默认分支 `k100` 基于 [iola1999/hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel) 的 v0.2.6（REDMI K90 移植），加上 REDMI K100（SM8750，代号 `warsaw`）需要的改动。使用方法和当前进展见顶层仓库。

K90 移植 fork 自 OOSEX GANG 的 [hackios-xnu-kernel](https://github.com/oosexgang/hackios-xnu-kernel)，本仓库保留两者的 Git 历史。

## 1. K100 改动

| 提交 | 内容 |
|---|---|
| `d26fb16` | DPU 的 QSEED3LITE 缩放器支持放大。K100 面板为 `1280×2772`，比 iOS 画面 `1206×2622` 大，启动参数 `fb_dpu_scale=1` 启用 |
| `b42be73` | DPU 缩放路径上的灵动岛遮罩改在缓存内存的临时行里处理，不再读回写合并映射的显存；每帧耗时从约 16 ms 降到约 2.3 ms |
| `b6103cd` | 开机菜单副标题改为 REDMI K100 |
| `5b13f2b`、`6fb19ef`、`3b9f0a6`、`10e7893` | GitHub Actions 构建内核并运行帧缓冲宿主测试 |
| `3716dc9` | Wi-Fi 国家码设为 CN，不做 11d 扫描。原来每次扫描前固件先跑约 5.6 秒的 11d 扫描，wifid 的每次扫描约 7 秒，且只扫 2.4 GHz；改后 0.5–1.6 秒，wifid 开始扫 5 GHz。6 GHz 信道不再报给 iOS（原来被当成编号 191 以上的 5 GHz 信道）。`wifi_11d=1` 恢复原行为 |
| `b150959` | 国家码为 CN 时把 5 GHz 补回交给固件的信道表。ath12k 对 5+6 GHz 的射频按国家的 6 GHz 规则定范围，CN 没有 6 GHz，信道表只剩 2.4 GHz，5 GHz 扫描全部启动失败 |
| `0687ebf` | 启动参数 `pcie_pins=154h`：Wi-Fi 上电前把 TLMM 154 设为输出高电平。Android 一直把这个脚拉高，Android 设备树里没有节点用到它；iOS 启动后它停在复位状态（输入、下拉），5 GHz 的 36–64 信道（5150–5350 MHz）就完全收不到，看起来是 5 GHz 射频通路上的开关。设好后各信道信号与 Android 相差 2 dB 以内，36 信道能加入并上网 |

排查卡顿时用的诊断代码不进 `k100`，保留在 `k100-diag` 分支：`fb_prof`（每帧分段计时）、`fb_memtest`（内存读写测速）和 `fb_ddr_mbps`（显示 DDR 带宽投票）。

5 GHz 的 36–64 信道原来在 iOS 下收不到信号，原因是 TLMM 154，见上表 `0687ebf`；K100 的启动参数要带 `pcie_pins=154h`。排查时试过的冷启动射频校准（`wifi_cbc=1`）与校准后的芯片重启留在 `k100-wifi5g` 分支，与这个问题无关；找到这个脚时用的引脚读取（`pin_dump`）和不联网的基带启动（`modem_offline`、`fw_slot`）留在 `k100-modem5g` 分支。

## 2. 构建

### 2.1 GitHub Actions

推送到 `k100` 后，[kernel.yml](.github/workflows/kernel.yml) 在 `macos-26-intel` 运行器上构建，不需要本地 Mac。

- 先运行 `tools/tests/` 里的三个帧缓冲宿主测试，失败时不编译内核。
- 产物上传为 `xnu12377-k100-macos-26-intel`，构建日志上传为 `build-logs-macos-26-intel`。
- 缓存 `xnu-src`、`xnu-deps/26` 和 `xnu-deps/build/ath12k`，只改驱动文件时约 5 分钟完成。
- 手动触发：`gh workflow run kernel.yml -r k100`。

### 2.2 本地 macOS

内核（`xnu-12377.121.6`）在 macOS 上用 Xcode 构建，依赖放在 Git 忽略的 `xnu-deps/26/`：

```sh
xnu26/apply.sh                                # 获取上游源码，应用 xnu26/patches/series，复制 xnu/files/ 与 xnu26/files/
xnu26/deps-macos.sh --stage1                  # 依赖源码与 SDK
xnu26/build-macos.sh exporthdrs installhdrs   # 导出内核头文件
xnu26/deps-macos.sh --stage2                  # 用内核头文件编译 libfirehose_kernel.a、libpthread_kext.a
tools/mk-ath12k.sh                            # Wi-Fi 驱动 ath12k，build-macos.sh 发现 out/ath12k.o 时链接进内核
xnu26/build-macos.sh                          # 构建内核
```

- 产物是 `xnu-src/xnu-12377.121.6/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837`。
- `xnu26/apply.sh` 在构建树已存在时直接退出；构建树里的修改用 `xnu26/export.sh` 导回仓库。
- loader：`EXTRA_CFLAGS=-DDIRECT_PHONE_PLAT xnuloader/build.sh`，产物是 `xnuloader/loader-phone.efi`。
- loader 镜像：`xnuloader/mkpayload.py` 封装载荷，`mkxnuimg.py` 把 BootShim、UEFI、载荷和设备树装配成 Android boot 镜像。步骤见顶层 [annibale UEFI 与 loader 镜像构建](https://github.com/hackios-NextGen/hackios-redmi-k90-annibale/blob/k100/docs/analysis/annibale-uefi-build.md)。
- K100 的 UEFI 平台包 `warsawPkg` 尚未公开；K90 的 UEFI 源码在 [hackios-mu-silicium](https://github.com/iola1999/hackios-mu-silicium) 的 `k90-port`，克隆到 `Mu-Silicium/`。

### 2.3 不重刷 boot 分区的测试

测试载荷可以经 loader 从内存运行，不动 `boot_a`：

1. 用 `xnuloader/mkpayload.py` 把新内核和系统盘封装成载荷。
2. 先让 loader 回到 `idle`。
3. 用 `fastboot -s xnuloader stage` 上传载荷，再执行 `oem run`。

测量时用 `oem sh` 让手机上的 `anntouch` 合成手势，再从 `oem log` 解析帧率。规则见顶层 [AGENTS.md 第 9 节](https://github.com/hackios-NextGen/hackios-redmi-k90-annibale/blob/k100/AGENTS.md#9-性能排查与真机迭代效率必须遵守)。

## 3. 目录

| 路径 | 内容 |
|---|---|
| `xnu26/` | 12377 内核：`patches/`（对上游文件的改动，由 `series` 指定顺序）、`files/`（12377 专用的新文件）、构建脚本 |
| `xnu/files/` | 内核驱动与子系统新文件。设备驱动在 `bsd/dev/`：Adreno 830（`adreno8*.c`）、按键、电量、调频、触摸、WCN7850 的 MHI 上电等；帧缓冲与 DPU 缩放在 `iokit/Kernel/MiniIOMobileFramebuffer.cpp` 及其 `MiniFramebuffer*.inc` |
| `xnuloader/` | 驻留 loader（UEFI 应用）：开机菜单、USB 传输、看门狗、接收内核日志；`mkpayload.py` 封装载荷 |
| `mkxnuimg.py` | 装配 loader 镜像 |
| `uefi/` | Mu-Silicium 的覆盖文件，见 [uefi/README.md](uefi/README.md) |
| `wifi/lx/` | ath12k 在本内核上编译所需的 LinuxKPI 层 |
| `tools/userland-driver/` | iOS 26 的 Metal 驱动，由顶层 `tools/k90auto/package.py` 与用户态 `userland/build.sh` 编译 |
| `tools/` | 主机工具与测试：`mk-fw-wifi.py`（从 modem 分区提取 Wi-Fi 固件）、`mk-ath12k.sh`、`reseal-loader-img.py`、`tests/test-fb-*.py`（帧缓冲宿主测试） |
| `common/` | 设备配置 `devices/annibale.conf` 与构建辅助脚本 |
| `.github/workflows/` | 内核 CI |
| `docs/` | 上游的移植指南 [PORTING.md](docs/PORTING.md) 与 [checks.md](docs/checks.md)（英文） |

## 4. 许可证

- 仓库不含 iOS 文件。系统盘在使用者自己的机器上由用户态仓库的 `ios26/fetch.sh` 从 IPSW 取出。
- 本仓库按 [Apple Public Source License 2.0](LICENSE) 发布。`xnu/`、`xnu26/` 是 XNU 的衍生作品，按 APSL 2.0 发布；loader、脚本等其余代码也按同一许可证发布。第三方代码保留各自的许可证，见下文。
- 内核链接的 ath12k（BSD-3-Clause-Clear）与 FreeBSD LinuxKPI（BSD-2-Clause）的版权与许可证全文见 [NOTICES.md](NOTICES.md)。
- `xnu/files/bsd/miscfs/apfs/libzbitmap/` 与 `xnu-deps/build/lzbitmap/` 是 libzbitmap（Corellium LLC，此处为 MIT）；`xnu/files/bsd/miscfs/apfs/libdeflate/` 是 libdeflate 1.24（Eric Biggers，MIT，见该目录的 `COPYING`）。
- `xnu/files/bsd/dev/mhi/mhi_boot.c` 与 `mhi_boot.h` 是 UniXNU 的 MhiBoot，未修改，BSD-2-Clause-Patent，取自 hakios-arm64e-dada（`bsd/dev/hakios_mhi_boot.c`）；`xnu/files/bsd/dev/mhi/mhi_pcie_fw.c` 参照该项目的 `bsd/dev/hakios_dada_wifi.c`（HakiOS，APSL 2.0）。
- ath12k、Linux 与 FreeBSD 的源码不在仓库里，由 `tools/mk-ath12k.sh` 下载固定版本。`wifi/lx/patches/*.patch` 是对 FreeBSD 头文件的修改，`wifi/lx/` 其余部分是本项目代码。`xnu-deps/build/ath12k/out/ath12k.o` 存在时构建的 12377 内核会链接 ath12k（BSD-3-Clause-Clear）和 FreeBSD LinuxKPI（BSD-2-Clause）代码。
- `prebuilt/uefi/mkbootimg.py` 来自 AOSP，Apache-2.0。
- HackiOS 是独立研究项目，与 Apple Inc. 没有关联，也没有得到其授权或认可。iOS、iPhone 和 Apple 是 Apple Inc. 的商标。

## 5. 致谢

REDMI K90 移植由 [iola1999](https://github.com/iola1999) 完成，本分支在其基础上适配 K100。

上游 HackiOS 由 OOSEX GANG 开发：[@oodze](https://t.me/oodze)（发起人）、[@netusd](https://t.me/netusd)、[@wannqn](https://t.me/wannqn)、[@hxfuxyyXD](https://t.me/hxfuxyyXD)，动态见 [t.me/oosexgangdevs](https://t.me/oosexgangdevs)。感谢原作者开放 XNU 移植、loader、驱动和构建工具。
