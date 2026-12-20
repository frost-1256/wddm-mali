# 泰山派 4M HDMI 热插拔上板测试

说明见 [HDMI-HPD.md](HDMI-HPD.md) 的 RK3588 一节。准备：救援 Windows 在启动菜单里；装 CI 的
`wddm-mali-g52-driver-arm64` 包（先导入证书，`pnputil /add-driver`，重启）。SSH 里执行：

```
$k='HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410\0\Device Parameters'
reg add $k /v HdmiHpd /t REG_DWORD /d 1 /f        # 每一轮改这里的级别
reg delete "$k\maliwddm" /f                        # 每轮重启前清 trace
reg query "$k\maliwddm" | findstr /i "Hpd_ Edid_ Mset_ Dsi_ Aud_ R88_ Scr_"
```

1. **不设 HdmiHpd（回归）**：和现在一样出桌面；trace 里 `Hpd_LevelFrom 3`，没有 `R88_*`。
2. **级别 1，HDMI 开机（显示器接 HDMI1）**：应有 `R88_FwKind 2`、`R88_Port 1`、`R88_Win`、
   `Hpd_Mapped 0x1FFF`、`Hpd_State 1`、`Edid_Status 0`。拔掉等 2 秒再插回：`Hpd_Changes` 加 2。
   - `Hpd_State` 不变但 `Hpd_Raw` 变：看 `Hpd_Raw` 第 8-12 位哪一位跟着线走，
     设 `HdmiHpdSource` 为 1（PORT_LEVEL，第 11 位）或 2（IHPD，第 10 位），重启再测。
   - 有 `R88_Off`：记下数值，回到 0。
3. **级别 1，换口**：拔 HDMI1，插 HDMI0：`R88_Switches 1`、`R88_Port 0`、新的 `Edid_Id`。
4. **级别 3，HDMI1 开机**：桌面正常；在设置里换一个分辨率：`Mset_Step 12`、`Mset_Status 0`，
   画面正常。再试 60 Hz 以外的刷新率，和 1440p@100 这类 340 MHz 以上的模式（`Mset_ScrScdc 3`）。
   拔插 HDMI1 三次，每次桌面回来。
5. **级别 3，换口**：拔 HDMI1，插 HDMI0：约 2 秒后桌面到 HDMI0，`R88_MsetPort 0`、`Mset_Status 0`。
   有声音的显示器上放一段声音（`Aud_Status 4`，没声音也记下来，不算失败）。
6. **级别 3，DSI 屏开机（不插 HDMI）**：屏正常，`R88_FwKind 3`、`R88_Panel 0x03200500`、
   `Hpd_Children 2`。插 HDMI：桌面到 HDMI，屏背光灭。拔掉：约 1 秒屏重新亮（`Dsi_Step 3`）。重复三次。
7. **黑屏时**：依次设 `HdmiDiag` 1（VP2 彩条）、2（驱动测试图），每次清 trace、冷启动、拍照，
   导出 `Mset_W_*`、`R88_*`、`Chk1_*`、`Chk2_*`、`Per_*`。

退路：没画面就拔掉 HDMI 重启（级别 1/2 不写任何寄存器），或进救援 Windows 用 `reg load` 把
`HdmiHpd` 改成 0。测完把 4M 留在 `HdmiHpd` 0。
