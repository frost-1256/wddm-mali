# Documents

| File | What it covers |
|---|---|
| [SETTINGS.md](SETTINGS.md) | Every registry switch, with its default and meaning |
| [M3.md](M3.md) | Mesa and Panfrost on Windows, `malikm`, the shim, GPU bring-up, tests without a board |
| [M5.2-PLAN.md](M5.2-PLAN.md) | `maliwddm`'s memory and submission model |
| [WDDM2.md](WDDM2.md) | WDDM 2.0: how it works, the fallback to 1.3, debugging a failed start |
| [D3D11-UMD.md](D3D11-UMD.md) | What the Direct3D UMD offers and how the KMD tells it |
| [PERF.md](PERF.md) | The present path, the GPU clock, the thermal guard, TDRs |
| [PERFDATA.md](PERFDATA.md) | GPU temperature and clock in Task Manager, the "RK3576 GPU" counters |
| [HDMI-HPD.md](HDMI-HPD.md) | HDMI hot-plug, the driver's mode set, HDMI audio, trace values |
| [DISPLAY-MODES.md](DISPLAY-MODES.md) | Resolutions and refresh rates |
| [DUAL-DISPLAY.md](DUAL-DISPLAY.md) | Panel and HDMI at once (`HdmiExtend`); board test in [Chinese](DUAL-DISPLAY-TEST.zh.md) |
| [G610-M4.md](G610-M4.md) | The RK3588's Mali-G610 under `maliwddm` (M4): design, settings, board test |
| [G610-M6.md](G610-M6.md) | The RK3588's display (M6): scan-out through the VOP2's IOMMU, then mode set and hot-plug |
| [RK3588-OTHER-BOARDS.md](RK3588-OTHER-BOARDS.md) | Running the driver on an RK3588 board other than the TaishanPi 4M: firmware, install, checks, reporting; also in [Chinese](RK3588-OTHER-BOARDS.zh-CN.md) |
| [RK3566.md](RK3566.md) | The RK3566 (TaishanPi 1M): what runs there and what the firmware does (board-tested) |
| [USBC-DP.md](USBC-DP.md) | DisplayPort over USB-C as a second display (`UsbcDp`, default off) |
| [CURSOR-GAMMA.md](CURSOR-GAMMA.md) | The VOP2 hardware cursor and gamma LUT (`HwCursor`, `VopGamma`, default off) |
| [EDGE-CREATEDEVICE.md](EDGE-CREATEDEVICE.md) | Edge and Chrome creating a D3D11 device on the Mali |
| [EDGE-PRESENT.md](EDGE-PRESENT.md) | Edge and Chrome presenting; the UMD log |
| [VIDEO-DECODE.md](VIDEO-DECODE.md) | D3D11 video decode on the RK3576 and the RK3588 |
| [CHROMIUM-VIDEO.md](CHROMIUM-VIDEO.md) | What Chrome and Edge need for hardware decode |
| [VULKAN.md](VULKAN.md) | Vulkan through panvk: ICD registration, setting it up, board results |
| [OPENCL.md](OPENCL.md) | OpenCL through rusticl on Panfrost: the ICD, board results |
