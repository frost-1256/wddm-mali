# wddm-mali

A Windows (WDDM) driver for the Arm Mali-G52 GPU in the Rockchip RK3576,
the Mali-G52 2EE in the RK3566 (JLCLab (LCKFB) TaishanPi 1M) and the
Mali-G610 in the RK3588 (TaishanPi 4M).
The user-mode half is Mesa's Panfrost under Mesa's D3D10 frontend, with
[our patches](mesa-patches/). The kernel-mode half, `maliwddm`, is new and
owns the display as well on the RK3576. Windows on these boards
([woa-rockchip](https://github.com/gahingwoo/woa-rockchip)) otherwise draws its
desktop on the CPU.

![FurMark through the OpenGL driver, the WDDM adapter's properties, and dxdiag](docs/imgs/tspi3m-2026-11-24-furmark-adapter.webp)

## Status

Tested on the JLCLab (LCKFB) TaishanPi 3M (and since 2026-11-26 the Radxa ROCK 4D, 12 GB) under Windows 11 23H2; the early
milestones ran on the ArmSoM CM5-IO. Switches and defaults:
[docs/SETTINGS.md](docs/SETTINGS.md).

| Feature | Status | Doc |
|---|---|---|
| Desktop composed on the GPU (DWM), VOP2 scan-out | board-tested | [PERF.md](docs/PERF.md) |
| WDDM 2.0 (falls back to 1.3 on a failed boot) | board-tested | [WDDM2.md](docs/WDDM2.md) |
| Direct3D feature level 10_1 | board-tested | [D3D11-UMD.md](docs/D3D11-UMD.md) |
| OpenGL 3.1 | board-tested | |
| ARM64, x64 and x86 programs | board-tested | |
| HDMI hot-plug, EDID modes and refresh rates, HDMI audio | board-tested | [HDMI-HPD.md](docs/HDMI-HPD.md), [DISPLAY-MODES.md](docs/DISPLAY-MODES.md) |
| Smaller modes scaled by the VOP2 | board-tested | [DISPLAY-MODES.md](docs/DISPLAY-MODES.md) |
| Panel and HDMI as an extended desktop (`HdmiExtend`) | off by default | [DUAL-DISPLAY.md](docs/DUAL-DISPLAY.md) |
| 702 MHz GPU clock on a 775 mV rail, thermal guard | board-tested | [PERF.md](docs/PERF.md) |
| GPU temperature and counters in Task Manager | board-tested | [PERFDATA.md](docs/PERFDATA.md) |
| Edge and Chrome page rendering on the GPU, Direct3D 11 windows (blt and flip model) | board-tested | [EDGE-PRESENT.md](docs/EDGE-PRESENT.md) |
| Video decode, H.264, HEVC, VP9, AV1, zero copy (`UmdVideo`), in Edge, Chrome and mpv | board-tested, on by default | [VIDEO-DECODE.md](docs/VIDEO-DECODE.md), [CHROMIUM-VIDEO.md](docs/CHROMIUM-VIDEO.md) |
| Feature level 11_0 for Chromium's video decoder (`UmdReportFL11`) | board-tested, on by default | [CHROMIUM-VIDEO.md](docs/CHROMIUM-VIDEO.md) |
| OpenCL (rusticl) | board-tested | [OPENCL.md](docs/OPENCL.md) |
| Vulkan 1.0 (panvk, not conformant, opt-in) | board-tested, windows at about 6 frames a second | [VULKAN.md](docs/VULKAN.md) |
| DisplayPort over USB-C as a second display (`UsbcDp`) | off by default; board-tested on the RK3588 only | [USBC-DP.md](docs/USBC-DP.md) |
| RK3566 (TaishanPi 1M, `RKCP6402`): rendering on the Mali-G52 2EE; the DSI screen and HDMI (up to 1080p, hot-plug) as two displays, each frame copied by the CPU | board-tested (Windows 11 22631) | [RK3566.md](docs/RK3566.md) |
| RK3588 (TaishanPi 4M, `RKCP7410`): rendering on the Mali-G610 (CSF), the desktop composed on the GPU; FurMark runs without GPU resets at 750 MHz; work in progress | board-tested (Windows 11 26H2) | [G610-M4.md](docs/G610-M4.md), [G610-M6.md](docs/G610-M6.md) |
| RK3588 displays: hot-plug on HDMI0 and HDMI1; DSI screen and HDMI as an extended desktop (on by default), touch on the screen; screen rotation in all 4 orientations with a second display on; Win+P "PC screen only" and "Second screen only" pick the right display; Duplicate with the screen (`HdmiDuplicate` 1, off by default; orientation changes in Duplicate do not apply). Work in progress | board-tested (Windows 11 26H2) | [HDMI-HPD.md](docs/HDMI-HPD.md), [DUAL-DISPLAY.md](docs/DUAL-DISPLAY.md) |
| RK3588 DisplayPort over USB-C (off by default). `UsbcDp` 1: adapter in before power-on. `UsbcDp` 2 with woa-rockchip's `rkusbcpd` (`rk3xi2c` from main eeffc33 or newer): hot-plug, cable replug and adapter flip without a reboot. Panel, HDMI and DP all at once does not work; use two. Work in progress | board-tested (Windows 11 26H2) | [USBC-DP.md](docs/USBC-DP.md) |
| RK3588 video decode through D3D11 (Edge, Chrome, ffmpeg): H.264, HEVC Main, VP9 profile 0; needs the firmware option "Video decoder (experimental)". AV1 Main on the separate AV1 decoder. HEVC Main 10, VP9 profile 2 and 10-bit AV1 with `UmdVideo10Bit` 1 (off by default). VP9 under 32x32 px decodes in software. Work in progress | board-tested (Windows 11 26H2) | [VIDEO-DECODE.md](docs/VIDEO-DECODE.md) |

Known limit: a heavy program makes the whole desktop wait.
After a board test, update this table: it is the one place that says what works.
All docs: [docs/](docs/README.md).

![Task Manager on the TaishanPi 1M: Rockchip RK3566 Mali-G52 2EE (WDDM), DirectX 11, feature level 10.1](docs/imgs/tspi1m-2026-12-12-taskmgr-gpu.png)

![TaishanPi 1M: HDMI at 1920x1080 and the 480x800 DSI screen as an extended desktop](docs/imgs/tspi1m-2026-12-13-dual-display.png)

## Milestones

2026-12-22: the Mali-G610 on the TaishanPi 4M (work in progress)

![TaishanPi 4M: GpuTest FurMark at 1024x640, 1112 points in 60 s, next to Task Manager's GPU page](docs/imgs/tspi4m-2026-12-22-furmark.png)

![TaishanPi 4M: the WebGL Aquarium in Edge at 60 fps, 500 fish, next to Task Manager's GPU page](docs/imgs/tspi4m-2026-12-22-edge-webgl.png)

2026-11-27: Microsoft Edge hardware accelerated on the Mali-G52 (WDDM 2.0), TaishanPi 3M

![edge://gpu on the TaishanPi 3M: compositing, WebGL and video decode hardware accelerated, ANGLE on the Mali-G52](docs/imgs/tspi3m-2026-11-27-edge-gpu.webp)

![Edge rendering a page on the Mali-G52 at 2560x1440](docs/imgs/tspi3m-2026-11-27-edge-page.webp)

## Installing

Needs Windows 11 23H2 on ARM64, test signing on (Secure Boot off), and
[edk2-rk3576 0.5.0](https://github.com/gahingwoo/edk2-rk3576/releases/tag/0.5.0)
or later, which powers the GPU and describes it in ACPI as `RKCP7402`.
On the RK3566 (TaishanPi 1M, `RKCP6402`): Windows 11 23H2 or later and the
[quartz64_uefi](https://github.com/gahingwoo/quartz64_uefi/releases)
firmware v2.3-tspi1m.2 or later; see [RK3566.md](docs/RK3566.md).

The driver is in the driver package of
[woa-rockchip](https://github.com/gahingwoo/woa-rockchip/releases) 0.5.0 or
later (0.7.0 or later for the RK3566 / TaishanPi 1M):
`rk3576-drivers-arm64-<version>.zip`, `install.cmd /online <board>`. Edge and
Chrome need no extra switch. CI's `wddm-mali-g52-driver-arm64` artifact is
the newest untested build; the steps are in
[INSTALL.txt](drivers/maliwddm/INSTALL.txt). No Visual C++ runtime is
needed: the user-mode driver has the C runtime linked in.

Everything is built in GitHub CI; there is no local Windows toolchain.

## Other RK3588 boards

The TaishanPi 4M is the only RK3588 board this is tested on, but the driver
is not tied to it. The firmware has to power the GPU and describe it in ACPI
as `RKCP7410`, as [our edk2-rk3588](https://github.com/gahingwoo/edk2-rk3588)
does for the 4M. [RK3588-OTHER-BOARDS.md](docs/RK3588-OTHER-BOARDS.md)
([简体中文](docs/RK3588-OTHER-BOARDS.zh-CN.md)) has the steps: firmware,
install, checks, and the way back from a black screen. If something breaks
on your board, open an
[issue](https://github.com/gahingwoo/wddm-mali/issues/new/choose). Pull
requests are welcome and are merged with you as the author:
[CONTRIBUTING.md](CONTRIBUTING.md).

## Hardware

| | |
|---|---|
| GPU | Mali-G52 (Bifrost, job manager), `rockchip,rk3576-mali` |
| Registers | `0x27800000`, 128 KiB |
| Interrupts | job SPI 347, MMU SPI 348, GPU SPI 349 (ACPI GSIV 379, 380, 381) |
| Power | domain `PD_GPU`; supply `vdd_gpu_s0`, RK806 BUCK5, 750 mV at power-on |
| Clock | `CLK_GPU`; the driver sets it, at most 600 MHz unless `GpuClkHigh` allows 702 |

The RK3566 (Mali-G52 2EE, `0xFDE60000`, GSIV 72, 73, 71) gets its clock from
the firmware; the RK3566 column of [RK3566.md](docs/RK3566.md) has the rest.

## History

Development started on the RK3576 Mali-G52 in October 2026. Mali-G610
(RK3588) support has been developed in this repository since December
2026: the first G610 code reached main on 2026-12-15 and the driver ran
on the G610 from 2026-12-16. G610 support is a work in progress.

## Acknowledgements

Thanks to [JLC](https://jlc.com/) (嘉立创) for sponsoring the JLCLab (LCKFB)
TaishanPi 3M, its MIPI DSI screen, the fan and the EC20 4G module, and to
[ArmSoM](https://www.armsom.org/) for sponsoring the CM5 module and the
CM5-IO board.

## License

GPL-2.0, see [LICENSE](LICENSE). Code taken from Mesa keeps its own
licence, mostly MIT.
