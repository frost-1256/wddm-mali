# Two displays at once (HdmiExtend)

The JLCLab (LCKFB) TaishanPi 3M's DSI panel and an HDMI monitor as one extended desktop.
On the 3M: off by default, not run on the board. The TaishanPi 4M
(RK3588) has its own arrangement, on by default and board-tested, below. TaishanPi 3M board test:
[DUAL-DISPLAY-TEST.zh.md](DUAL-DISPLAY-TEST.zh.md). Code: `dual_calc.h`
(decisions and register values, `tests/dual-host`), `hdmi.c`
(`MwHdmiPanelToVp2`, `MwHdmiVp2Park`), the end of `hpd.c`, `scanout.c`
(`MwScan2*`), `command.c`. No firmware change.

## Turning it on

`HdmiExtend` 1 takes effect on a DSI boot with `HdmiHpd` 3, which a DSI
boot needs set by hand. It reports two VidPN sources and ignores
`HdmiExclusive`. On an HDMI boot it does nothing (`Dual_On 0`). Set 0 or
delete the value and reboot to turn it off. Settings: see
[SETTINGS.md](SETTINGS.md).

## How it works

| Outputs in use | Panel | HDMI |
|---|---|---|
| Panel alone | VP0, Esmart0 (as the firmware) | off |
| HDMI alone | off (backlight off, MIPI0 on no port) | VP0, Esmart0 |
| Both | VP2, Esmart1 | VP0, Esmart0 |

The panel moves to VP2 only while both are in use and goes back to VP0
through the panel restore when HDMI is unplugged or "PC screen only" is
chosen. With HDMI unplugged the hardware is as it is without `HdmiExtend`.

| From | To | Steps (`MwDualSteps`) |
|---|---|---|
| panel on VP0 | both | panel to VP2 (VP0 to standby first), HDMI mode set on VP0 |
| both | panel alone | park VP2 (MIPI0 off it, standby, Esmart1 off), panel on VP0 |
| both | HDMI alone | backlight off, park VP2 |
| HDMI alone | both | panel to VP2, backlight on |
| panel on VP0 | HDMI alone | backlight off, HDMI mode set |

VP2 for the panel: dclk_vp2_src = CPLL / 15 (66.67 MHz), DCLK_VP2 on it,
`OVL_LAYER_SEL(2)` 0xfff1, the three VP2 mixers with the firmware's
values, BG_DLY 16; Esmart1 on port 2, AXI bus 0, read IDs 0x12/0x13,
opaque, no scaling, ARGB8888 at the firmware's framebuffer; VP2 timing in
standby; then VP0 to standby, MIPI0_IF_CTRL 0x8010003b (MUX 2, PCLK_DIV,
PIN_POL 3), VP2 released. The DSI host and the panel are never touched.
Esmart1 is used because it is on AXI bus 0 like Esmart0, so the existing
VOP2 IOMMU setup covers it.

What Windows sees: two sources and two children (panel internal and
always connected, HDMI hot-plug aware); Extend by default. Any source may
drive any target, one path per source and per target. Clone (Duplicate)
is refused. Rotation on source 0 only; source 1 is identity. Modes are
independent: the panel's one mode, and on HDMI everything `HdmiHpd` 3
offers. Each source has its own framebuffer and window; the emulated
vsync notifies each active target. A UMD-created primary's source is
decided by its size (`MwDualSourceOf`).

## The RK3588 (TaishanPi 4M)

On by default (`HdmiExtend` 1) on a DSI boot, with `HdmiHpd` 3. Board-tested
2026-12-20: both outputs lit, touch on the panel, HDMI0 and HDMI1,
resolution changes, unplug and replug, Win+P both ways. `HdmiExtend` 0
goes back to exclusive.
Board test: [DUAL-DISPLAY-RK3588-TEST.zh.md](DUAL-DISPLAY-RK3588-TEST.zh.md).
Code: `rk3588_hdmi_calc.h` (`MwR88DualMix` and friends, `tests/rk3588-host`),
`hdmi.c` (`R88Vp0Program`, `R88Vp0Park`, `MwR88PanelWindow`).

| Outputs in use | Panel | HDMI |
|---|---|---|
| Panel alone | VP2, the firmware's window (Esmart2) | VP0 parked |
| HDMI alone | VP2, window and backlight off | VP0, Esmart0 |
| Both | VP2, as the firmware left it | VP0, Esmart0 |

The panel never leaves VP2: its timing, clock, MIPI and DSI host are not
written, only its window's enable. HDMI is always on VP0 (mainline: max
4096x2304), so the modes offered are what VP0 and the reserved framebuffer
(3840x2160) take. DCLK_VOP0 runs from the HDMI PHY's pixel clock
(`clk_hdmiphy_pixel0/1`, CLKSEL_CON112 8:7), as mainline has it for HDMI on
VP0. The overlay: the firmware gives VP0 no layer and VP1 layers 0..3; the
first HDMI mode set moves a free Esmart of VP1's (Esmart0) to layer 0 and
sets PORT0_MUX 0 (OVL_PORT_SEL 0xA5A47738 -> 0xA4A47730, OVL_LAYER_SEL
0x76543210 -> 0x76543012). VP2's layers and mux do not change. If the
firmware's overlay is not that shape, `R88_DualOff` says why and the
driver stays single-source with `HdmiExclusive`.

The panel child is `D3DKMDT_VOT_INTERNAL` and always connected, so Windows
keeps the touchscreen on it. Rotation is offered on the panel's path
alone, on whichever VidPN source Windows puts it: the driver swaps that
source with its own source 0, which has the rotated copies and presents
(`MwDualSwapSrc`, `Dual_SrcSwap`, `Dual_RotOffer`). `Dual_Commit` and the
`Per2_*` values are the driver's sources.

Win+P "PC screen only" lights dxgkrnl's anchor target alone and "Second
screen only" every other one. dxgkrnl ranks a target with no EDID below
one with an EDID before it looks at the output technology, so an
EDID-less panel lost to HDMI and the two choices came out swapped.
`PanelEdid` (RK3588 default 1) gives the panel child an EDID of its own
timing (`MwPanelEdid`, `Panel_Edid`); its size is `PanelSizeMm` (width
<< 16 | height) or `PanelDiagonal` (tenths of an inch, default 101).
The panel's monitor then has a new identity, so Windows forgets its old
settings for it once. Board-tested 2026-12-21: both Win+P choices pick the
right display, and the panel rotates in all 4 orientations with an
external display on.

Trace: `R88_HdmiVp` (0 with HdmiExtend), `R88_LayerSel`, `R88_DualWin`,
`R88_DualOff` (1 VP0 already has layers, 2 VP1 has fewer than two, 3 no
free Esmart), `R88_Mix`, `R88_MixWait`, `R88_ParkHold`, `R88_PanelWin`,
with the `Dual_*` values below.

## Duplicate with the panel (RK3588, HdmiDuplicate)

`HdmiDuplicate` 1 (default 0, board-tested 2026-12-21) lets Win+P
"Duplicate" put the panel and HDMI or DP on one source. The source is the
panel's (its mode and rotation); the second display keeps its own timing
and shows the desktop upright and letterboxed, black around. Its window
(Esmart0 on VP0, or Esmart1 on VP1 for DP) scales with mainline's
`vop2_setup_scale` values (`MwR88CloneScale`: up to 8x up, under 2x down).
The window cannot read the panel's buffer (the desktop turned for the
panel), so every flip of the panel's source is copied (scan-out is off for
it) and also written upright into the second display's framebuffer
(`MwHpdCloneCopy`). Only timings the window can scale the panel's desktop
to in every orientation are offered for the second display. Blt presents
without a flip reach it at the next flip. The source has two targets at
two refresh rates; a primary of it describes the rate dxgkrnl created its
shared primary with, not the panel's (otherwise dxgkrnl never lets the
source flip: both screens black, `Per_PrimCreates` and `Per_VisOff`
climbing). Each emulated vsync of the source is reported on both targets,
as two CRTCs would raise it: with the panel's alone the source's flips
never retired (a TDR with the GPU idle every few seconds, then 0x116).
A rotation Windows gives the second display's path (the primary clone
path) turns the panel's source as one on the panel's path does
(`Upd_Path`). Trace: `Dup_Setting`,
`Dup_Commit` (the second display's target, 0xFF none), `Dup_Size`,
`Dup_Win`, `Dup_Copies`, `Dup_Skips`, `Dup_Vsyncs` (vsyncs on the second
display's target), `R88_CloneWin`, `Dup_Ref` (Hz x 100:
second display << 16 | panel), `Dup_Primary` (path importance, second
display << 8 | panel; 1 primary), `Per_SharedRef`, `Per_LastDescRef`,
`Per_DescRefFix`. Board test:
[DUPLICATE-RK3588-TEST.zh.md](DUPLICATE-RK3588-TEST.zh.md).

On the board: panel and HDMI duplicate, scaled and letterboxed, no
flicker; leaving Duplicate parks the second display black.

Orientation in Duplicate: dxgkrnl checks a rotation Settings pins against
the rotation support the path holds, before asking the driver anything
(`PinContentRotation`, 0xC01E0306). A path Windows creates holds identity
only, and the clone's paths arrive with the rotation already pinned, so
the driver restates every rotation on both clone paths whether pinned or
not (`MwDualSupportUpdate`); `Dual_RotOffer` and `Dual_RotOffer1` then
show bit 16 in Duplicate. Before that, Windows reverted the change without
asking IsSupportedVidPn. Only Offset0 is offered, so the two paths of the
clone turn together (path-independent rotation, wddm2plan.h). Not yet
board-tested.

## Trace values

Under `Device Parameters\maliwddm`, with those in [HDMI-HPD.md](HDMI-HPD.md):

| Name | Meaning |
|---|---|
| `Hpd_ExtendSetting`, `Dual_On` | The setting as read; two sources reported. |
| `Dual_IsSup` | Last changed IsSupportedVidPn: paths \| topology reason << 4 \| path reason << 8 \| supported << 12 \| source 0's target << 16 \| source 1's << 24 (0xFF none). Topology reasons: 1 clone, 2 a target twice, 3 no such source/target, 4 too many paths, 5 source 1 rotated. |
| `Dual_SupRing0`..`7`, `Dual_SupRingN` | The last IsSupportedVidPn topologies (a repeat is not written again), newest at (N - 1) % 8, in Windows' source ids: paths (bits 0-1) \| supported << 2 \| topology reason << 3 \| path reason << 6 \| failing path << 9 (3 none) \| first two paths a byte each from bit 16: source \| target << 2 \| rotated << 4 \| source mode pinned << 5 \| target mode pinned << 6 \| 0x80 (`MwDualSupWord`). |
| `Dual_ComRing0`..`3`, `Dual_ComRingN` | The same for each CommitVidPn, every path of the functional VidPN (those being switched off have no source mode pinned); bits 6-8 the panel's VidPN source. |
| `Dual_Commits`, `Dual_Commit` | Commits; source 0's target << 24 \| source 1's << 16 \| panel port before << 8 \| after (0 VP0, 2 VP2, 15 off). |
| `Dual_Steps` | Steps run, a nibble each, first lowest: 1 park, 2 panel on VP0, 3 panel to VP2, 4 HDMI, 5 backlight on, 6 off. |
| `Dual_Step` | Each step as it ends: step << 28 \| status. |
| `Dual_P2Step`, `Dual_P2Div`, `Dual_P2Hold`, `Dual_P2Vp0Hold`, `Dual_P2IfCtrl`, `Dual_P2Status` | The move to VP2: last stage (1 VP2 standby, 2 clock, 3 overlay and window, 4 timing, 5 VP0 standby, 6 MIPI0 on VP2, 7 done), divider, DSP_HOLD seen per port, IF_CTRL written. |
| `Dual_ParkHold` | VP2 reported DSP_HOLD when parked. |
| `Dual_Bind0`, `Dual_Bind1`, `Dual_Same0`, `Dual_Same1` | A source given a target: target << 28 \| Esmart << 24 \| port << 20 \| width & 0x3FF << 10 \| height & 0x3FF; or nothing changed. |
| `Dual_PanelVp`, `Dual_CommitStatus`, `Dual_Fails` | After the commit. |
| `Panel_Edid` | The panel's EDID: width << 16 \| height in mm; 0 none. |
| `Dual_RotOffer`, `Dual_RotOffer1` | Rotation offered on the panel's path / another target's path, when it changes: target \| source << 8 \| offered << 16 \| the clone's second display << 17 \| the path's rotation (D3DKMDT_VPPR_*, 0xFE unpinned) << 20 \| a transformation of the path was the pivot << 28 \| which (1 scaling, 2 rotation) << 29. |
| `Upd_Path` | Last changed UpdateActiveVidPnPresentPath: target \| source << 8 \| rotation << 16 \| clone << 24. |
| `Per2_*` | Source 1's snapshot: Flips, Scanned, Copied, CopySkips, NotMapped, Invisible, Vsyncs, ToFbs, Blts, Target, State (active \| visible << 1 \| on a primary << 2), Fb, PanelVp, Src0Target. |

## Known issues

- Not run. The least certain step is the panel's move to VP2; VP2 has
  never been driven by this driver or the firmware.
- Mainline gives VP2 `max_output` 1920x1080 and the panel has 1280 lines;
  both Linux kernels run it on VP2 at 800x1280.
- Windows may keep a refused source-to-target assignment (clone); Win+P
  Extend sets it again.
- The emulated vsync is about 60 Hz for both targets; the panel runs at
  55.7 Hz.
- `HdmiDiag` and the `Chk*` snapshots describe VP0 only.
