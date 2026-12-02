<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 内置屏幕 HiDPI

屏幕保持 `native-gop-display-builtin=1`，保留亮度滑块及系统的「更大字体／默认／更多空间」界面。内部屏幕的 ProductID 使用 SkyLight 所需的内置显示器编码，使显示覆盖配置能匹配这块屏幕。

GPU 以 2× 分辨率绘制桌面。DPU 的四条 VIG/QSEED 管线将该画布缩放至 3392×2400 面板；200% 的画布恰好等于面板像素，直接扫描。GPU 合成的光标随桌面帧一同扫描；另外提供带占用检查的 DMA4/DMA5 光标路径，该路径需单独记录真机验证结果。没有 CPU 桌面缩放回退；硬件拒绝时记录 `hardware-scale-refusals`，不会将低清 CPU 合成作为成功呈现。

百分比以 3392×2400 为 100%，逻辑宽高取最接近的整数。配置仅提供以下五个 2× HiDPI 选项：

| 缩放 | 逻辑桌面 | GPU 渲染画布 |
| --- | --- | --- |
| 150% | 2261×1600 | 4522×3200 |
| 175% | 1938×1371 | 3876×2742 |
| 200%（默认） | 1696×1200 | 3392×2400 |
| 225% | 1508×1067 | 3016×2134 |
| 250% | 1357×960 | 2714×1920 |

面板分辨率与 DSI 时序不随缩放改变。非整数比例需要重采样；200% 是逐像素对应的 2× 模式。目前 macOS 27 的原生图标界面仅推荐 200%、225%、250%；150%、175% 已通过硬件切换验证，但仍需从分辨率列表选择。五档全部出现在原生图标中这一界面问题尚未解决。系统在「显示所有分辨率」中另外生成的 1× 模式也不属于上表的 HiDPI 档位。

## 安装显示配置

先构建并安装包含此显示驱动的启动文件，再在平板 macOS 的仓库根目录运行：

```sh
sudo tools/display-hidpi
```

安装器检查 OnePlus Pad 2 Pro 的 NativeGopDisplay，然后仅写 macOS Data 卷上的显示配置。重启后生效。`tools/display-hidpi --check` 只检查设备和配置，不执行安装。

配置路径为 `/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8750`。删除该文件并重启可恢复系统自动生成的尺寸。

## 硬件边界与恢复

缩放仅接管已验证的四条 VIG、线性 BGRA、全屏输出路径。源分割使用统一的 21 位相位进度，避免四条管线分别取整产生接缝。SMMU 每个映射窗口增至 64 MiB，保留四个窗口与末尾保护页；光标当前使用的窗口不能被淘汰。

只有 DMA4/DMA5 未被任一 CTL 使用、四个混合器几何匹配且目标混合层空闲时，才启用硬件光标。光标支持预乘透明度、屏幕边缘裁剪及左右半屏交界。源几何、缩放寄存器、光标管线、混合器与活动管线掩码均保存原值，回到启动帧缓冲及错误恢复时还原。

此处的单条逻辑显示管线容量表示提交给 IOMFB 的完整桌面画布；物理扫描仍由四条 VIG 分担。渲染容量包括 150% 画布及行对齐余量，不改变面板时序。

## 主机测试

在已应用驱动补丁的源码树中，令 `STAGED_PACKAGE` 指向其 `package` 目录：

```sh
mkdir -p /tmp/erhai-display-tests
python3 drivers/soc/display/dpu/board-header.py boards/erhai/board.toml \
  /tmp/erhai-display-tests/ErhaiDpuBoard.h
c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I /tmp/erhai-display-tests -I "$STAGED_PACKAGE/PianoDpu" \
  drivers/soc/display/tests/scaling.cpp -o /tmp/erhai-display-tests/scaling
/tmp/erhai-display-tests/scaling
c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I /tmp/erhai-display-tests -I "$STAGED_PACKAGE/PianoDpu" \
  drivers/soc/display/tests/hardware-cursor.cpp -o /tmp/erhai-display-tests/cursor
/tmp/erhai-display-tests/cursor
```

缩放测试检查五档源范围、分割相位连续性、寄存器还原与硬件版本拒绝；光标测试检查半屏分割、裁剪、混合、寄存器还原与管线占用拒绝。原有 `PianoDpu/tests/dpu_flip_host.cpp` 和 `NativeGopDisplay/tests/gop_host.cpp` 继续检查映射、翻页故障恢复与呈现时序。主机模型不能代替真机面板观察。
