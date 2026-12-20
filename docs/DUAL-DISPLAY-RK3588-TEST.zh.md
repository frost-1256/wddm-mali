# 泰山派 4M 双屏扩展（HdmiExtend）上板测试

说明见 [DUAL-DISPLAY.md](DUAL-DISPLAY.md) 的 RK3588 一节。DSI 屏 + 一台 HDMI 显示器。装驱动只用
`pnputil /add-driver maliwddm.inf`（**不要加 /install**，它会热替换正在显示的驱动，4M 上会挂死），然后重启：

```
$k='HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410\0\Device Parameters'
reg add $k /v HdmiExtend /t REG_DWORD /d 1 /f
reg delete "$k\maliwddm" /f                        # 每轮重启前清 trace
reg query "$k\maliwddm" | findstr /i "R88_ R88Rb_ Dual_ Hpd_ Mset_ Dsi_ Per2_"
```

1. **回归（HdmiExtend 0）**：先不设，按 HDMI-HPD-RK3588-TEST.zh.md 第 6 步跑一遍独占模式，结果应和现在一样。
2. **只接屏冷启动（HdmiExtend 1）**：屏正常、触摸正常。trace：`R88_HdmiVp 0`、`R88_DualOff 0`、
   `R88_DualWin 0`、`R88_LayerSel 0x76543210`、`Dual_On 1`、`Hpd_Exclusive 0`、`Hpd_Children 2`。
   `R88_DualOff` 不是 0：记下来，回到 0，不往下测。
3. **插 HDMI**：屏保持亮，HDMI 出桌面，Win+P 是“扩展”。trace：`R88_Mix 0xa4a47730`、
   `R88_MixWait` 小于 500、`Mset_Status 0`、`Dual_Bind0` 或 `Dual_Bind1` 中一个高 4 位是 1（HDMI）、`Dual_Steps 0x43`。
   - 触摸点屏幕，光标落在屏上，不落在 HDMI 上。
   - 屏和 HDMI 各拖一个窗口过去，都流畅；`Per2_Scanned` 在涨。
4. **改分辨率**：HDMI 换 2560x1440@60、1920x1080@60、3840x2160@30（若显示器支持），每次屏不闪、
   不黑。屏方向四个方向都改一次（设置里不应是灰的；`Dual_RotOffer` 0x10000 或 0x10100），HDMI 不受影响。
5. **拔 HDMI**：屏不闪不黑，窗口回到屏上；`R88_ParkHold 1`、`Dsi_Status 0`。插拔各三次。
6. **只用第二屏（Win+P）**：屏背光和画面都灭（`R88_PanelWin 0`），HDMI 正常；再切回“扩展”，屏回来（`R88_PanelLit 1`；没回来就导出 `R88_ChildPower`、`R88Rb_*`）。
7. **HDMI0 / HDMI1**：两个口各测一次第 3、5 步（`R88_MsetPort` 0 / 1）。
8. **HDMI 灰屏/黑屏时**：插上 3 秒后导出 `R88Rb_*`（窗口、VP0、overlay、IOMMU 回读）。再依次设
   `HdmiDiag` 1（VP0 彩条）、2（驱动测试图，不走 flip），每次清 trace、重启、插 HDMI、拍照、导出整个键。

只有板子能回答：VP0 从 HDMI PHY 取像素时钟是否锁定、改 overlay 时屏是否闪一下、Esmart0 在 VP0 上
经 IOMMU 取图是否有 fault（`Per_Fault*`）、触摸是否仍映射到屏。

退路：拔 HDMI 重启，或 `reg add $k /v HdmiExtend /t REG_DWORD /d 0 /f`；进不了系统就进救援 Windows
用 `reg load` 改同一个值。测完把 4M 留在 `HdmiExtend` 0，结果告诉我再定默认值。
