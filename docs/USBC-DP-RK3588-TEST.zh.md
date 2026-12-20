# 泰山派 4M USB-C DP（UsbcDp）上板测试

说明见 [USBC-DP.md](USBC-DP.md) 的 RK3588 一节。固件用板上的 v1.1-tspi4m.1（或更新的 fork master），
setup 里 "USB-C DisplayPort" 保持开。**USB-C 转 DP 转接头和 DP 显示器在开机前插好**（Windows 下没有热插拔）。
装驱动只用 `pnputil /add-driver maliwddm.inf`（不加 /install），然后：

```
$k='HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410\0\Device Parameters'
reg add $k /v UsbcDp /t REG_DWORD /d 1 /f
reg delete "$k\maliwddm" /f                        # 每轮重启前清 trace
reg query "$k\maliwddm" | findstr /i "Dp_ Dual_ Hpd_Children Per3_"
```

1. **串口先看固件**：`DP alt mode: configured ... pin C (4 lanes)`，关机前 `UsbcDp: ExitBootServices, alt mode kept for the OS`。
   冷启动串口一行都没有：断电重来一次（12-16 见过一次）。记下插头方向（正/反各测一次）。
2. **回归（UsbcDp 0）**：屏 + HDMI 扩展和现在一样；trace 里 `Dp_Setting 0`，没有别的 `Dp_*`。
3. **屏 + DP（不接 HDMI）**：`Dp_Pmu` 第 17 位为 1、没有 `Dp_Off`、`Dp_Fw`、`Dp_Pads`（正插 0x01030204，反插 0x03010004）、
   `Dp_Lanes 4`、`Dp_Caps0`、`Dp_EdidSize` ≥ 128、`Dp_Modes` > 0、`Dp_Child 2`、`Dp_Sources3 1`、`Hpd_Children 3`、
   `Dp_On 1`、`Dp_Connected 1`。设置里出现 DP 显示器，选“扩展”后：`Dp_Step 7`、`Dp_TrainStep 4`、`Dp_TrainRate`
   （低 16 位 540/270/162）、`Dp_Dclk`、`Dp_GenInt` 第 6 位为 0、`Dp_Status 0`、`Dual_Bind2` 或 `Dual_Commit3`。
4. **屏 + HDMI + DP 三屏**：三块都亮，各拖一个窗口；`Per2_Scanned`、`Per3_Scanned` 在涨。触摸仍落在屏上。
5. **DP 改分辨率**：1920x1080@60、1280x720、2560x1440（显示 59 Hz 属正常，GPLL/5）、3840x2160@60（若支持）。
   每次 `Dp_Status 0`，屏和 HDMI 不闪。
6. **显示器关再开 / 拔转接头后面的 DP 线再插**：约 2 秒内回来，`Dp_Changes` 加 1。
7. **只 HDMI 启动 + DP**（拔掉屏）：`Dp_Child 1`、`Dp_Sources3 0`，两屏扩展。最后关机、重启各两次，无蓝屏/WHEA。

失败时导出整个 `$k\maliwddm` 并拍照：

- `Dp_Off 1`：PD_VO0 没开，刷固件分支 `tspi4m-dp-os`（ExitBootServices 打开 PD_VO0）再测。
- `Dp_Off 3` 或 `5`：固件没把 alt mode / DP 电源留给系统，带上串口日志。
- `Dp_Off 6`：记下 `Dp_MixOff` 和 `R88_PortSel`、`R88_LayerSel`。
- 训练失败（`Dp_TrainStep` 停在 2/3）：记下 `Dp_TrainStatus`、`Dp_TrainDrive`、`Dp_TrainDrive23`、`Dp_Ropll`。
- 训练成功但 DP 黑屏：`Dp_GenInt`、`Dp_IfEn`、`Dp_IfPol`、`Dp_Mix`、`Per3_*`。

只有板子能回答：PD_VO0 在 ExitBootServices 后是否开着；clk_aux16m_0 改到 15.84 MHz 后 AUX 是否应答；
4 lane 训练和 RK3588 的 typec 驱动表是否够；Esmart1 放到 VP1 底层后是否有画面、是否影响屏和 HDMI。

退路：`reg add $k /v UsbcDp /t REG_DWORD /d 0 /f` 后重启，或拔掉转接头重启；进不了系统就进救援 Windows
用 `reg load` 改同一个值。测完把 4M 留在 `UsbcDp` 0。
