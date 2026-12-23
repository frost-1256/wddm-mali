# wddm-mali

A Windows (WDDM) GPU driver for Rockchip boards: the Mali-G52 in the RK3576
and the RK3566, and the Mali-G610 in the RK3588 (work in progress).
The user-mode half is Mesa's Panfrost under Mesa's D3D10 frontend, with
[our patches](mesa-patches/). The kernel-mode half, `maliwddm`, is new and
drives the displays too. Windows on these boards
([woa-rockchip](https://github.com/gahingwoo/woa-rockchip)) otherwise draws its
desktop on the CPU.

The NPU of the RK3576 and the RK3588 has a Windows driver of its own,
[woa-rockchip-npu](https://github.com/gahingwoo/woa-rockchip-npu). Both work in
the same Windows; on the TaishanPi 4M Task Manager lists the GPU and the NPU.

![RK3588, TaishanPi 4M: GpuTest FurMark at 1024x640, 1112 points in 60 s, next to Task Manager's GPU page](docs/imgs/tspi4m-2026-12-22-furmark.png)

## Status

"board-tested" means seen working on the board named above the table.
Switches and defaults: [docs/SETTINGS.md](docs/SETTINGS.md).

### RK3588 (Mali-G610), work in progress

JLCLab (LCKFB) TaishanPi 4M, Windows 11 26H2, ACPI `RKCP7410`. For other
boards see [below](#other-rk3588-boards).

| Feature | Status | Doc |
|---|---|---|
| Desktop, Direct3D 10_1 and OpenGL 3.1 on the GPU, 750 MHz | board-tested | [G610-M4.md](docs/G610-M4.md), [G610-M6.md](docs/G610-M6.md) |
| HDMI hot-plug, both ports | board-tested | [HDMI-HPD.md](docs/HDMI-HPD.md) |
| DSI screen and HDMI as an extended desktop, touch on the screen | board-tested | [DUAL-DISPLAY.md](docs/DUAL-DISPLAY.md) |
| Screen rotation, also with a second display on | board-tested | [DUAL-DISPLAY.md](docs/DUAL-DISPLAY.md) |
| Duplicate with the screen (`HdmiDuplicate` 1) | board-tested, off by default | [DUAL-DISPLAY.md](docs/DUAL-DISPLAY.md) |
| DisplayPort over USB-C (`UsbcDp`), hot-plug with woa-rockchip's `rkusbcpd` | board-tested, off by default; use two displays at most | [USBC-DP.md](docs/USBC-DP.md) |
| Video decode in Edge, Chrome and ffmpeg: H.264, HEVC, VP9, AV1 | board-tested; needs the firmware option "Video decoder (experimental)", and for AV1 firmware newer than v1.1-tspi4m.1 | [VIDEO-DECODE.md](docs/VIDEO-DECODE.md) |
| 10-bit video: HEVC Main 10, VP9 profile 2, AV1 (`UmdVideo10Bit` 1) | board-tested, off by default | [VIDEO-DECODE.md](docs/VIDEO-DECODE.md) |
| GPU clock by load, 198 to 750 MHz (`GpuDvfs` 1) | board-tested, off by default | [G610-M4.md](docs/G610-M4.md) |
| A GPU hang or fault resets only the program that caused it (`CsfIsolate` 1) | board-tested, off by default | [G610-M4.md](docs/G610-M4.md) |
| Desktop at a higher GPU priority than programs (`G610Csg` 1) | board-tested, off by default | [G610-M4.md](docs/G610-M4.md) |
| OpenCL (rusticl): 15.2 GFLOP/s in SGEMM 1024, 14.4 GB/s in vecadd | board-tested, ARM64 programs only | [OPENCL.md](docs/OPENCL.md) |
| Vulkan, GPU temperature in Task Manager | not yet | |

### RK3576 (Mali-G52)

JLCLab (LCKFB) TaishanPi 3M and Radxa ROCK 4D, Windows 11 23H2; the early
milestones ran on the ArmSoM CM5-IO. ACPI `RKCP7402`.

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
| DisplayPort over USB-C as a second display (`UsbcDp`) | off by default, not run on the RK3576 | [USBC-DP.md](docs/USBC-DP.md) |

### RK3566 (Mali-G52 2EE)

JLCLab (LCKFB) TaishanPi 1M, Windows 11 23H2 (22631), ACPI `RKCP6402`.

| Feature | Status | Doc |
|---|---|---|
| Desktop on the GPU | board-tested | [RK3566.md](docs/RK3566.md) |
| DSI screen and HDMI (up to 1080p, hot-plug) as two displays | board-tested; the CPU copies each frame | [RK3566.md](docs/RK3566.md) |

Known limit: a heavy program makes the whole desktop wait.
After a board test, update these tables: they are the one place that says what works.
All docs: [docs/](docs/README.md).

![Task Manager on the TaishanPi 1M: Rockchip RK3566 Mali-G52 2EE (WDDM), DirectX 11, feature level 10.1](docs/imgs/tspi1m-2026-12-12-taskmgr-gpu.png)

![TaishanPi 1M: HDMI at 1920x1080 and the 480x800 DSI screen as an extended desktop](docs/imgs/tspi1m-2026-12-13-dual-display.png)

## Milestones

2026-12-22: the Mali-G610 on the TaishanPi 4M (work in progress)

![TaishanPi 4M: the WebGL Aquarium in Edge at 60 fps, 500 fish, next to Task Manager's GPU page](docs/imgs/tspi4m-2026-12-22-edge-webgl.png)

2026-11-27: Microsoft Edge hardware accelerated on the Mali-G52 (WDDM 2.0), TaishanPi 3M

![edge://gpu on the TaishanPi 3M: compositing, WebGL and video decode hardware accelerated, ANGLE on the Mali-G52](docs/imgs/tspi3m-2026-11-27-edge-gpu.webp)

![Edge rendering a page on the Mali-G52 at 2560x1440](docs/imgs/tspi3m-2026-11-27-edge-page.webp)

2026-11-24: FurMark through the OpenGL driver on the Mali-G52, TaishanPi 3M

![FurMark through the OpenGL driver, the WDDM adapter's properties, and dxdiag](docs/imgs/tspi3m-2026-11-24-furmark-adapter.webp)

## Installing

Test signing on, Secure Boot off, and for your SoC:

| | Windows on ARM64 | Firmware | Driver package |
|---|---|---|---|
| RK3588 (TaishanPi 4M) | Windows 11 23H2 or later, tested on 26H2 | [edk2-rk3588 v1.1-tspi4m.1](https://github.com/gahingwoo/edk2-rk3588/releases/tag/v1.1-tspi4m.1) or later | 0.8.0 or later |
| RK3576 | Windows 11 23H2 at most | [edk2-rk3576 0.5.0](https://github.com/gahingwoo/edk2-rk3576/releases/tag/0.5.0) or later | 0.5.0 or later |
| RK3566 (TaishanPi 1M) | Windows 11 23H2 or later | [quartz64_uefi v2.3-tspi1m.2](https://github.com/gahingwoo/quartz64_uefi/releases) or later | 0.7.0 or later |

The package is `rockchip-drivers-arm64-<version>.zip` from the
[latest woa-rockchip release](https://github.com/gahingwoo/woa-rockchip/releases/latest),
one package for all three SoCs. Take 0.8.1 or later: it fixes security
problems in the GPU driver of 0.7.0 and 0.8.0. Run
`install.cmd /online <board>`; the board ids are `tspi4m`, `tspi3m`, `cm5io`,
`rock4d` and `tspi1m`. Another RK3588 board, the Orange
Pi 5 Pro included: follow
[RK3588-OTHER-BOARDS.md](docs/RK3588-OTHER-BOARDS.md) instead.

On the RK3588, 0.8.0 and 0.8.1 have no HDMI hot-plug, second display or video
decode; they come with a later one.

CI's `wddm-mali-g52-driver-arm64` artifact is the newest untested build, for
all three SoCs too; the steps are in
[INSTALL.txt](drivers/maliwddm/INSTALL.txt).

Everything is built in GitHub CI; there is no local Windows toolchain.

## Other RK3588 boards

We test only on the TaishanPi 4M, but the driver is not tied to it. On the
Orange Pi 5 Pro it runs on Windows 11 25H2, reported by the contributor who
added that board to
[our edk2-rk3588](https://github.com/gahingwoo/edk2-rk3588). On any other board
the firmware has to power the GPU and describe it in ACPI as `RKCP7410`, as it
does for these two. [RK3588-OTHER-BOARDS.md](docs/RK3588-OTHER-BOARDS.md)
([简体中文](docs/RK3588-OTHER-BOARDS.zh-CN.md)) has the steps: firmware,
install, checks, and the way back from a black screen. If something breaks
on your board, open an
[issue](https://github.com/gahingwoo/wddm-mali/issues/new/choose).
If it works, a short board report helps too. Pull requests are welcome and are merged with you as the author:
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
