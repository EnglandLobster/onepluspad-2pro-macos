<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 内置屏幕 HiDPI

NativeGopDisplay 保持 `native-gop-display-builtin=1`，保留系统亮度滑块和「更大字体／更多空间」缩放界面。内部屏幕的 ProductID 需要采用 SkyLight 的内置显示器型号编码；直接使用外接显示器的数值格式会进入未知型号分支，导致对应的显示覆盖配置不被读取。

先构建并安装包含此显示驱动的启动文件。然后在平板的 macOS 中，从仓库根目录运行：

```sh
sudo tools/display-hidpi
```

安装器先检查 OnePlus Pad 2 Pro 的 NativeGopDisplay，只写 macOS Data 卷中的显示配置，不刷写启动文件、不修改分区、不自动重启。重启 macOS 后生效。`tools/display-hidpi --check` 只检查设备与配置。

配置提供十二个 2× 档位，以下是逻辑桌面尺寸；实际渲染缓冲的宽高均为其两倍，面板仍扫描完整的 3392×2400 像素。

| 逻辑桌面 | 渲染缓冲 |
| --- | --- |
| 1120×792 | 2240×1584 |
| 1200×849 | 2400×1698 |
| 1280×906 | 2560×1812 |
| 1320×934 | 2640×1868 |
| 1360×962 | 2720×1924 |
| 1400×991 | 2800×1982 |
| 1440×1019 | 2880×2038 |
| 1504×1064 | 3008×2128 |
| 1560×1104 | 3120×2208 |
| 1600×1132 | 3200×2264 |
| 1664×1177 | 3328×2354 |
| 1696×1200 | 3392×2400 |

系统在原生图标界面中挑选推荐尺寸。其余尺寸可从显示设置的分辨率列表中选择；列表中的低分辨率版本属于系统另外生成的 1× 模式。

驱动将缩放或裁剪后的源矩形合成到完整的目标矩形，避免小尺寸桌面只占左上角。原生尺寸继续走原有直接翻页路径。缩放不会改变 DSI 时序。

移除此配置时，仅删除 `/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8750` 后重启。内置屏幕识别与亮度控制仍由驱动负责。

## 缩放合成测试

在已按构建流程应用显示补丁的源码树上运行，`STAGED_DISPLAY` 指向该树的 `package/NativeGopDisplay`：

```sh
c++ -std=c++17 -O1 -g -fsanitize=address,undefined \
  -I "$STAGED_DISPLAY" drivers/soc/display/tests/scaling.cpp -o /tmp/erhai-scaling-test
/tmp/erhai-scaling-test
```

该测试检查源／目标尺寸、双线性采样通道、行缓存边界、单像素输入和刷新任务的矩形传递。上游 `tests/gop_host.cpp` 仍检查原有的合成、翻页和帧完成时序。
