# Hardware cursor and gamma (HwCursor, VopGamma)

The VOP2 draws the mouse pointer in a window of its own, and applies
gamma ramps (Night light, calibration, `IDXGIOutput::SetGammaControl`)
in each port's gamma LUT. RK3576 (TaishanPi 3M, ROCK 4D, CM5-IO) and
RK3588 (TaishanPi 4M) only. Both are off by default and have not been run
on a board. Code: `drivers/maliwddm/vop2x.c`, the arithmetic in
`vop2x_calc.h` (`tests/vop2x-host`).

## Turning them on

```
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters" /v HwCursor /t REG_DWORD /d 1 /f
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters" /v VopGamma /t REG_DWORD /d 1 /f
```

(`RKCP7410` on the RK3588.) Reboot. Delete the values to go back.
Settings: [SETTINGS.md](SETTINGS.md).

## Cursor

Monochrome, colour and masked-colour pointers up to 64x64. Where the
hardware cursor cannot be used, the driver refuses the shape and Windows
draws the pointer itself, as it does today:

- a rotated or scaled (smaller source mode) desktop, or Duplicate;
- a shape that inverts the screen (the text I-beam; masked colour with
  XOR colour other than black);
- no free window on the port.

Windows by port:

| SoC | Port | Cursor window |
|---|---|---|
| RK3576 | VP0 (HDMI, or the panel alone) | Esmart2, layer 1 |
| RK3576 | VP1 (USB-C DP), VP2 (panel next to HDMI) | Esmart3, layer 1 |
| RK3588 | VP2 (panel, or HDMI on an HDMI boot) | Esmart3, the port's top layer as the firmware left it |
| RK3588 | VP0 (HDMI next to the panel), VP1 (DP) | none: software cursor |

On the RK3588 the overlay is shared by all ports, and giving VP0 or VP1
another layer would move every port after it, so the driver only uses a
free Esmart that is already the port's top layer.

## Gamma

`GammaRampCaps` is reported, so Windows sends Night light and
calibration as a 256-entry ramp; DXGI applications send their 17-point
curve (the UMD's gamma caps). Both become the port's 1024-entry LUT; an
identity ramp turns it off. The LUT is loaded again after the driver's
own mode set on that port, after each commit and back in D0. Not done:
the WDDM 2.3 colour matrix (the driver reports WDDM 2.0), the RK3588 3D
LUT, a limited-range ramp (the driver outputs full-range RGB), and the
second display of a Duplicate.

RK3576: the driver never reads VOP2 registers, so a port's `VP_DSP_CTRL`
is only known once the driver's own mode set has written it. A port the
firmware set up (the panel at `HdmiHpd` 0, HDMI before its first mode
change) gets no LUT unless `VopGamma` is 3, which takes VP0's value to be
what the driver itself would write.

## Trace values

Under `Device Parameters\maliwddm`:

| Name | Meaning |
|---|---|
| `Vx_Cursor`, `Vx_Gamma` | The settings as used (0 on another SoC). |
| `Vx_BufPa` | The cursor buffers' address (0: not allocated). |
| `Vx_CurBind` | A cursor window set up: source \| port << 4 \| Esmart << 8 \| primary Esmart << 12 \| layer << 16. |
| `Vx_CurWhy` | Last change of the cursor's state: reason \| source << 8 (0x80: from a position). Reasons: 0 hardware, 1 no path, 2 rotated, 3 scaled, 4 Duplicate, 5 no scan-out, 6 no free window, 7 shape refused (kind << 4), 8 busy. |
| `Vx_R88NoWin`, `Vx_R88PortSel`, `Vx_R88LayerSel` | RK3588: why the port has no cursor window (1 no layers, 2 a Cluster on top, 3 the primary on top, 4 other port, 0x10 Esmart power domain off, 0x20 the window is in use) \| port << 8, and the overlay read. |
| `Vx_Ramp` | Last change of a ramp: source \| type << 4 \| on << 8 \| reason << 12 (9: RK3576 port value unknown) \| port << 16 (0xFF none). |
| `Vx_Commits`, `Vx_Counts` | Commits seen; binds \| LUT loads << 8 \| refused shapes << 16 \| deferred moves << 24, a byte each. |
