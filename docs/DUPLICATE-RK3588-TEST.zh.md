# 泰山派 4M 复制模式（HdmiDuplicate）上板测试

说明见 [DUAL-DISPLAY.md](DUAL-DISPLAY.md) 的 Duplicate 一节。DSI 屏 + HDMI 或 USB-C DP 显示器。
装驱动：在只有屏的桌面上 `pnputil /add-driver maliwddm.inf /install`，然后重启。

```
$k='HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410\0\Device Parameters'
reg add $k /v HdmiDuplicate /t REG_DWORD /d 1 /f
reg delete "$k\maliwddm" /f                        # 每轮重启前清 trace
reg query "$k\maliwddm" | findstr /i "Dup_ Dual_ R88_CloneWin Mset_ Per_ Tdr Csf"
```

1. **回归（HdmiDuplicate 0）**：扩展、只用屏、只用第二屏、屏旋转都和现在一样；Win+P“复制”没反应（预期）。
2. **HdmiDuplicate 1，屏 + HDMI，Win+P“复制”**：屏照常；HDMI 显示同一个桌面，正着，左右或上下黑边，
   不拉伸变形。trace：`Dup_Setting 1`、`Dup_Commit 1`、`Dup_Size`（横屏 0x05000320）、`Dup_Win`、
   `R88_CloneWin` 非 0，`Per_` 里 `Dup_Copies` 一直涨、`Dup_Skips` 不涨，`Per_Flips` 和 `Dup_Vsyncs` 一直涨。
   不闪、没有 `TdrCount`。闪了就导出 `Tdr*_` 和 `Dup_Primary`。
   `Per_LastDescRef` 应等于 `Per_SharedRef`；两屏刷新率不同时 `Per_DescRefFix` 非 0，`Dup_Ref` 是两边的刷新率。
3. **动起来**：拖窗口、播视频，两边同步；鼠标在 HDMI 上也看得到。记下大概的流畅程度。
4. **旋转**：复制模式下把屏转成竖屏再转回横屏（设置里的方向）。HDMI 跟着变成竖的桌面（两侧黑边）
   再变回来；`Dup_Size` 变成 0x03200500 再变回。
5. **分辨率**：设置里换 HDMI 的分辨率（第二屏那一栏如果能换），黑边跟着变，画面不糊不错位。
6. **切回**：Win+P“扩展”，再“复制”，再“只用屏”，各两次。扩展时 HDMI 是满屏正常桌面（不是缩小的），
   屏一直亮。
7. **DP**：把 HDMI 换成 USB-C DP 显示器，重复第 2、4、6 步（`Dup_Commit 2`）。
8. **出问题**：HDMI 黑或花屏时导出整个 `maliwddm` 键，加 `R88Rb_*`，拍照。

只有板子能回答：Esmart 缩放的滤波和边缘是否正常、复制拷贝的帧率、Windows 是否真的选“保持宽高比”
缩放、第二屏的刷新率是否正确。

退路：`reg add $k /v HdmiDuplicate /t REG_DWORD /d 0 /f` 重启，回到现在的行为。
