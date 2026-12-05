<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 架构

[English](ARCHITECTURE.en.md)

```text
Linux 主机
│  输入：从 Apple 官方获取的 macOS 系统、SDK、KDK，以及本仓源码
│
├─▶ tools/build    构建安装包（仅供自用，不可分发）
└─▶ tools/install  经 USB 写入 macOS 分区
                       │
                       ▼
一加平板 2 Pro 启动
│  原厂引导程序（XBL → ABL，已解锁，不作修改）；原厂 Gunyah 虚拟化层保留在 EL2
│
└─▶ boot_a 第 0 段（Stage 0）
     ├─▶ 原厂 Android 内核（仅含 Android 布局，按请求或充电/recovery 模式进入）
     └─▶ 板级 UEFI → macos_esp 上的 UniXNU 启动菜单（UniXNU.efi）
          ├─▶ Ubuntu：经 Ext4Dxe 从 linux_rootfs 读取内核并移植设备树
          └─▶ macOS：DarwinBoot 从 ESP 分区读取 BOOT.BIN
               └─▶ XNU 内核：Apple 开源内核与本项目补丁，运行于 EL1
                    └─▶ 原生驱动：显示、GPU、存储、触控、手写笔、键盘、Wi‑Fi、音频、传感器、电源、相机
                         └─▶ macOS 桌面

存储分区：Android（16 GiB）│ Linux（可选）│ macOS：ESP · 系统卷 · Data
```

各层对应仓库里的目录：

```
原厂 XBL / TZ / Gunyah → ABL（已解锁，不改动）
  → 板级 UEFI（firmware/）
  → DarwinBoot：加载内核集合，由板级参数生成设备树（boot/、boards/）
  → XNU，EL1，4 KiB 页（kernel/）
  → 内核扩展（drivers/）
  → macOS 用户态（userland/、image/）
```

- **Gunyah 留在 EL2。** 这台设备上拿不到 EL2，所以不运行 Apple 原版的 16 KiB 页内核，而是从公开的 XNU 源码构建。
- **芯片通用与板级分开。** `drivers/soc/` 只依赖 SM8750 这颗芯片，板级差异只出现在 `boards/<板>/board.toml` 和 `drivers/board/<板>/`。
- **硬件事实来自 Linux 移植。** 地址、时序、上电顺序对照同设备的主线 Linux 驱动和设备树。

## 启动方式

| 方式 | 入口 | 用途 |
| --- | --- | --- |
| 临时启动 | 电脑执行 `fastboot boot` | 开发和测试，不写启动分区 |
| 单系统（`macos`） | `boot_a` 写入 `tools/boot-hook.py --no-android` 生成的 Stage 0 + UEFI 入口 | 默认启动 macOS，按住音量下打开 UniXNU 启动菜单 |
| 多系统（`android-macos`、`linux-macos`、`android-linux-macos`） | `boot_a` 写入 `tools/boot-hook.py` 合成的 Stage 0 入口，ESP 运行 `UniXNU.efi` | 统一菜单按默认项、`boot-switch next` 或按键在已装系统间切换 |

需要已解锁 Bootloader、专用 macOS 分区及本地构建的载荷；仅有小型启动镜像还不够。[构建说明](BUILD.md)包含完整依赖和系统卷入口，首次安装从[安装说明](INSTALL.md)开始。

### 临时启动

平板进入 fastboot 后，在电脑执行：

```sh
fastboot -s DEVICE_SERIAL boot /path/to/macos-boot.img
```

默认开发配置五分钟后自动复位，回到已装的系统。只读配置使用临时 Data；`--persistent-data` 将 Data 保存在专用 `macos_data` 分区。`--esp` 配置从 `macos_esp` 的 `EFI/DARWIN/BOOT.BIN` 读取载荷。

### Stage 0 与统一启动菜单

安装器在主机上用 `tools/boot-hook.py` 生成 `boot_a`（含 Android 的布局用 `--android` 原地保留原厂 Android v4 GKI 内核，不含 Android 的布局用 `--no-android`），先经 `fastboot boot` 临时启动验证默认系统健康，再一次性写入 `boot_a`。日常切换和升级都不再改写 `boot_a`。

开机时 ABL 进入 Stage 0（`boot/stage0/`）：充电和 recovery 模式在含 Android 时直接跳回原厂内核，其余情况检查热启动保留信箱（`0x9cb00000`）与 SPMI 音量键，默认进入内置 UEFI 和 `macos_esp` 上的 `EFI/UniXNU/UniXNU.efi`。`UniXNU.efi` 读取 `EFI/UniXNU/unixnu.toml`：macOS 由 `EFI/DARWIN/BOOT.BIN` 启动，Linux 由 `Ext4Dxe.efi` 读取 `linux_rootfs` 的 `/boot/erhai/` 并从 ABL 实时设备树移植校准与授权内存，Android 由 Stage 0 在下次复位时直进原厂内核。在系统内通过 `boot-switch next` 设置一次性启动目标，在 Ubuntu 内还可用 `boot-switch list` 与 `boot-switch default` 查看和修改默认项（macOS 内 `macos_esp` 只读，只提供 `next` 与 `clear-attempts`）。

### 启动守卫与回退

常驻系统用 `--reset-after 0` 构建，由内核启动守卫与 Stage 0 计数共同看护：开机 180 秒内 WindowServer 未执行则复位；桌面就绪后 `org.erhai.boot-healthy` 调用 `boot-switch clear-attempts` 清零尝试计数。连续失败时 `UniXNU.efi` 自动优先尝试 `BOOT.PREV.BIN` 与 `UniXNU.prev.efi`，并在菜单停住等待选择。不带 `--reset-after 0` 的构建默认 300 秒后复位。

## 存储

内部存储使用专门建立的三个分区：

| 分区 | 类型 | 内容 |
| --- | --- | --- |
| `macos_esp` | EFI System，FAT32，1 GiB | `EFI/DARWIN/BOOT.BIN`、`VERSION`，以及其他固件和本机校准文件 |
| `macos_root` | Apple APFS | 系统卷（OS 和 SystemOS），至少 48 GiB（`boards/erhai/board.toml` 的 `macos_root_gib`） |
| `macos_data` | Apple APFS 类型 | Data 覆盖层；初始内容是 `BOOT.BIN` 里的 Data 种子，由驱动展开 |

`BOOT.BIN` 包含内核集合、Apple 设备树、Data 种子、项目映像和信任缓存。项目映像装着项目自己的组件，启动时只读叠在项目专属的目录上，所以升级换 `BOOT.BIN` 时它们一起更换，见[构建](BUILD.md#完整桌面构建)。UEFI 按 GPT 类型和 `macos_esp` 名称识别只读窗口，从中读取 `BOOT.BIN`。

写盘规则：能写内部存储的代码只接受类型 GUID 是 Apple APFS、并且名字是 `macos_root` 或 `macos_data` 的分区；`macos_esp` 在固件和 XNU 内只读。原厂引导链、B 槽和校准分区不作修改。构建产物包含本地取得的 Apple 和原厂组件，不随源码分发。

## 各子系统的实现

| 子系统 | 实现 |
| --- | --- |
| CPU 与内存 | 八个 CPU 核心启用；按目标内存图接管可用内存，16 GB 机型约 14.8 GiB。内存图在构建前从本机读出。PianoThermal 按负载调频，保留温度保护 |
| 系统根卷 | 从内部 UFS 读取 macOS 系统 |
| 显示与图形 | Adreno 830 GPU 渲染（Turnip），原生 DPU 零拷贝翻转与中性色彩矩阵（PCC）；面板扫描实测约 119.876 Hz（不代表应用帧率） |
| 应用 | arm64 命令行程序与 AppKit 图形窗口，包括 ad-hoc 签名应用；支持原版 CotEditor 键盘编辑与保存 |
| 触屏 | 控制器初始化、固件通信与 HID 输入驱动接入 |
| 主动笔 | HID 笔输入、压感、倾斜与扫描开关 |
| 键盘盖 | 键盘、媒体键、Caps 状态同步、睡眠停机；每次控制会话打开盖子 MCU 的触控板开关；独立 HID 子设备以 MT2 USB 格式发送五槽绝对触点和机械点击，经 AppleMultitouchTrackpadHIDEventDriver 和 AppleMultitouchDevice 交给 WindowServer 识别手势 |
| Wi‑Fi | PianoWifi、WCN7860 固件、supplicant、桌面开关和 CoreWLAN 入网程序；5 GHz WPA2、系统接口关联、DHCP、DNS 与 HTTPS 访问 |
| 蓝牙 | WCN7860 固件从原厂 `bluetooth_a` 分区加载，经内核 POSIX H4 串口兼容垫片接入原版 `BlueTool` 与 `bluetoothd`（经典蓝牙与 BLE 发现、配对及 A2DP 音频传输） |
| 声音 | 系统原生音频输出、六路 AW88261 功放；ADSP 固件从原厂 `modem_a` 分区只读加载；WCD9390 双麦 48 kHz 双声道录音 |
| 电池与充电 | 系统电量、电源接入与净充放电状态；按来源选择充电通路：原装 SUPERVOOC 与 PPS 经两颗 SC8547A 电荷泵直充，标准 PD 与 QC 固定 9 V，失败时回到 5 V 并退避重试；电芯监督：判满与再充、按温度调整充电电压与电流、过压停充；充电期间保持唤醒 |
| 背光 | 系统亮度调节、两颗 KTZ8868 双背光同步与显示熄屏/唤醒 |
| 传感器（自动亮度与自动旋屏） | 环境光传感器作为原生 HID 事件服务交给 CoreBrightness 自动调节亮度；加速度计驱动四方向自动旋转与触控坐标同步映射 |
| 睡眠与唤醒 | `s2idle` 系统睡眠，支持电源键、霍尔盖与定时器唤醒，唤醒后 Wi‑Fi 自动重连 |
| USB-C | Type-C UCSI 角色感知与 xHCI 主机控制器借还切换。设备模式下的开发配置提供实时内核日志、用户态串口、键鼠输入及 CDC-NCM 文件传输 |
| 视频解码 | Iris VPU 3.5 驱动和 VideoToolbox 接入已有；默认不接管 VideoToolbox（`piano-video-vt=0`），1080p H.264/HEVC 播放还有问题 |
| 外接显示器 | 已接入 USB-C 端口状态；尚无实际 DP 链路训练和外屏输出 |
| 相机 | 专用 `ErhaiCamera.app` / `erhai-camera` 前后摄固定焦点 PNG 抓帧；不含自动对焦、录像或系统通用摄像头接口 |
| 手电筒 | 后置四通道开关，默认 400 mA，最高 1000 mA；`piano-torch` 命令行控制 |
| 温度 | 硬件温度读数 |

### PMIC 上电与复位历史

开机后运行 `ioreg -r -c PianoThermal -l -w0 | grep pmic-pon-log`，可读取驱动启动时保存的 PMK8550 FIFO。驱动先通过只读 SPMI 观察通道核对每个已声明 SDAM 的容量，再读取 FIFO。首行给出保留的记录数、FIFO 容量和下一写入位置。每条非零记录按时间从早到晚编号。已支持的上电触发源、复位触发源、复位类型和故障显示解码结果，其他事件按硬件顺序显示全部四字节，例如 `#0 raw=0x00100040`。末行列出最近最多八条原始记录。环已满时较早的历史可能已被覆盖。SDAM 容量不足、采样期间游标变化或读取失败时，属性显示具体错误。

可对照关机前与下次启动后的两份快照。例如，复位类型 `SHUTDOWN` 后出现上电触发源 `RTC_ALARM`，表示 PMIC 依次记录了关机和 RTC 闹钟上电。`PS_HOLD` 表示信号名，需按事件字段区分复位触发和上电触发。寄存器布局和事件码见[一加厂商驱动](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8750/blob/fe7332c9b344a4000a3fc92bb72dcac76c4d7bc5/drivers/soc/qcom/pmic-pon-log.c)。

## 名字的来历

一加平板 2 Pro 的代号是 `erhai`，本项目自己写的驱动和工具用 `Erhai` / `erhai-` 前缀。

很多驱动和启动参数以 `Piano` / `piano-` 开头（例如 PianoVideo、PianoA830、`piano-video=6`、`kern.piano_bootargs`）。它们来自 Leo Zhang 的 [UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)，piano 是小米平板 8 Pro 的代号；这台平板与一加平板 2 Pro 同为 Snapdragon 8 Elite（SM8750）。这些驱动按钉住的上游版本取源码、再打本项目的补丁，所以沿用上游的名字，以便继续合入上游的修复。名字里的 piano 不表示它们只适用于小米平板。来源和许可见 [NOTICE](../NOTICE)。
