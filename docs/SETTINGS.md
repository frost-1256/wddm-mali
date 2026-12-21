# Settings

Every switch the driver reads. All are `REG_DWORD`. A value that is not
there means the default. Other docs link here instead of repeating this.

## Where they live

| Key | Path | Read |
|---|---|---|
| Device Parameters | `HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters` (`RKCP6402` on the RK3566, `RKCP7410` on the RK3588) | at adapter start, unless the table says otherwise |
| Parameters | `HKLM\SYSTEM\CurrentControlSet\Services\maliwddm\Parameters` | once, in DriverEntry: a change needs a full reboot |

The subkey `Device Parameters\maliwddm` holds the driver's trace values
(`Hpd_*`, `Tdr<n>_*`, `Fail_*`, `Probe2000\Wd_*` and so on). It is for
reading. A setting written there has no effect.

Example:

```
reg add "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7402\0\Device Parameters" /v HdmiHpd /t REG_DWORD /d 3 /f
```

To go back to the default, delete the value (`reg delete ... /v HdmiHpd /f`).

## Device Parameters

### User-mode driver

Read at each adapter query (new processes see a change, no reboot) unless
noted. Details in [D3D11-UMD.md](D3D11-UMD.md).

| Name | Default | Meaning |
|---|---|---|
| `UmdDdi` | 101 | 100: D3D10.0 DDI, feature level 10_0. 101: D3D10.1 DDI, 10_1. 110 and 111 are defined but not implemented (treated as 101). |
| `UmdFeatureLevel` | 0xa000 | Passed to the UMD; not used by it. |
| `UmdDxgi12` | 0 | Reserved for the DXGI 1.2 DDI; not used. |
| `UmdMsaa` | 1 | Multisample answers. 0: none. 1: only in msedge.exe, chrome.exe, msedgewebview2.exe, d3dprobe.exe. 2: every process. 4 and 5 act as 1 and 2. Reboot to change. |
| `UmdRedirect` | 3 at WDDM 2.x, 2 at 1.3 | DXGI redirection. 1: no process (at 2.x a D3D11 window then shows nothing). 2: the browsers above, by name. 3: every process. See [EDGE-PRESENT.md](EDGE-PRESENT.md). The files `C:\mali\noredirect` and `C:\mali\redirect` override it. |
| `UmdReportFL11` | 1 | 0: off. 1: feature level 11_0 and the D3D11.1 interface for Chromium's GPU process only (`--type=gpu-process`). See [CHROMIUM-VIDEO.md](CHROMIUM-VIDEO.md). |
| `UmdCopyOnGpu` | 1 | Texture copies on the GPU. 0: on the CPU. |
| `UmdReadbackOneCopy` | 1 | A read-back present copies the frame once. |
| `UmdMergeSubmit` | 1 | A batch's vertex/tiler and fragment chains go out as one render. |
| `UmdCopyBatch` | 1 | A GPU copy becomes a draw in the open batch, with no flush. |

The last four reach running processes within about a second.

### Video decode

A change needs a full restart. Details in
[VIDEO-DECODE.md](VIDEO-DECODE.md).

| Name | Default | Meaning |
|---|---|---|
| `UmdVideo` | 2 | 0: off. 1: D3D11.1 interface and a video device with no profiles in mpv, ffmpeg, ffplay, ffprobe, vlc, vdectest, d3dprobe. 2: as 1, with the decoder's profiles when `\\.\VDPU383` opens. 3: as 2 in every process except dwm, logonui, consent. Above 3 counts as 0. |
| `UmdVideoCodecs` | 0 | Profiles offered, bit 0 H.264, 1 HEVC Main, 2 VP9 profile 0, 3 AV1 Main. 0: all four. 1: H.264 only. Read only with `UmdVideo` set. On the RK3588 AV1 (bit 3) only with `UmdVideoAv1` 1. |
| `UmdVideoAv1` | 1 | RK3588 only. 1: AV1 Main on the SoC's AV1 decoder (`ACPI\RKCP0981`, vdpu383.sys `\\.\VPU981`); the profile is listed only when that device answers. 0: no AV1 profile. |
| `UmdAv1Synth` | 0 | AV1 tile wrapping. 0: one OBU_TILE_GROUP. 1: an OBU_FRAME with a 16-byte zero frame header. |
| `UmdVp9Mpp` | 0 | VP9 frame contexts. 0: as the spec says. 1: reset all four on intra frames (as MPP). 2: write the adapted context (as MPP). 3: both. |
| `UmdVideoAsync` | 0 (RK3588: 1) | 1: H.264 and HEVC pictures decoded into the application's texture are queued to a worker thread instead of waited for one at a time (UMD `D3D10UMD_VDEC_ASYNC=1` does the same). |
| `UmdVideo10Bit` | 0 | RK3588 only (ignored elsewhere). 1: HEVC Main 10 and VP9 profile 2 decoder profiles with P010 output; each picture is decoded as NV15 and unpacked into the application's P010 texture on the CPU (no zero copy). AV1 Main also takes P010 (10-bit AV1, the AV1 decoder writes P010, copied). Needs the codec's bit of `UmdVideoCodecs`. Board-tested with ffmpeg (HEVC Main 10 and AV1 10 bit, bit exact) and in Edge. |
| `UmdVideoZeroCopy` | 1 | The decoder writes into the application's texture. 0: copy every picture. |
| `UmdVideoKmd` | 1 | The decoder's calls go through maliwddm ([CHROMIUM-VIDEO.md](CHROMIUM-VIDEO.md), C2): no process opens `\\.\VDPU383`. 0: the UMD opens it itself, which needs vdpu383.sys's `UserAccess`. |

The decoder driver `vdpu383.sys` (woa-rockchip) has its own key,
`HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP0383\0\Device Parameters`:
`UserAccess` 0 (leave it: players go through maliwddm; 1: desktop processes
may open `\\.\VDPU383`, 2: also low-integrity and app-container processes,
both test boards only, with `UmdVideoKmd` 0) and `Iommu` 1 (the maliwddm
path needs it).

### Display

Read at adapter start. Details in [HDMI-HPD.md](HDMI-HPD.md),
[DISPLAY-MODES.md](DISPLAY-MODES.md) and [DUAL-DISPLAY.md](DUAL-DISPLAY.md).

| Name | Default | Meaning |
|---|---|---|
| `ScanOut` | 1 | The VOP2 reads primaries directly. 0: every frame is copied into the firmware framebuffer. |
| `ScaledModes` | 1 | Below `HdmiHpd` 3: smaller source modes, upscaled by the VOP2. 0: the firmware's size only. |
| `RotateFlips` | 0 | At 180 degrees, the driver also rotates flips of the screen's own size. |
| `HdmiHpd` | 3 on an HDMI boot, 0 on a DSI panel boot (RK3588: 3 on both) | 0: nothing. 1: poll HPD and read the EDID, trace only. 2: report plug, unplug and the EDID to Windows, no mode set. 3: the driver's own HDMI mode set and HDMI audio. A value set by hand wins over the boot default. |
| `HdmiHpdSource` | 0 | HPD bit. 0: `IOC_HDMI_HPD_STATUS` bit 3. 1: bit 6. 2: the GPIO4_PC1 pad. RK3588: 0 LEVEL_INT, 1 HPD_PORT_LEVEL, 2 IHPD_PORT (SOC_STATUS1). |
| `Rk3588HdmiPort` | unset | RK3588 with `HdmiHpd` 1 to 3: 0 HDMI0 only, 1 HDMI1 only. Unset: the firmware's port, then whichever has a monitor. |
| `HdmiHpdPollMs` | 200 | HPD poll period, 50 to 2000. |
| `HdmiHpdDebounceMs` | 1000 | A level counts after holding this long, 300 to 10000. |
| `HdmiAudio` | 1 | 0: no audio setup after a mode set. |
| `HdmiDiag` | 0 | 1: VP0 colour bars after the mode set. 2: eight bars and a white frame in the driver's framebuffer. |
| `HdmiExclusive` | 1 | Level 3 on a DSI boot: the panel is reported gone while HDMI is connected. 0: report both (HDMI stays black with one source). Ignored with `HdmiExtend` 1. |
| `HdmiDefault60` | 1 | Level 3: the preferred mode is the largest size at the rate nearest 60 Hz. 0: the monitor's preferred timing. |
| `HdmiExtend` | 0 (RK3588: 1) | 1, on a DSI boot with `HdmiHpd` 3: panel and HDMI as an extended desktop. RK3588: HDMI on VP0 next to the panel, board-tested ([DUAL-DISPLAY.md](DUAL-DISPLAY.md)). 0: exclusive. |
| `HdmiDuplicate` | 0 | RK3588 with the panel: 1 allows Duplicate (Win+P), the second display showing the panel's desktop scaled and letterboxed ([DUAL-DISPLAY.md](DUAL-DISPLAY.md)). Board-tested; leaving Duplicate parks the second display black. Known issue: an orientation change in Duplicate does not apply. |
| `PanelEdid` | 0 (RK3588: 1) | RK3588 with the panel: gives the panel an EDID so Win+P "PC screen only" and "Second screen only" pick the panel and the external display. Side effect: Windows sees the panel as a new monitor once (scale may reset). |
| `HdmiMaxPixels` | 8294400 (3840x2160) | Size of the level 3 framebuffer; larger modes are not offered. 1280x720 to 4096x2304. When that much contiguous memory is not there at start, 2560x1600 (`Hpd_ReserveFellBack`). |
| `HdmiScrambling` | 1 | Level 3: modes above 340 MHz TMDS (up to 600) with HDMI 2.0 scrambling, for a sink whose EDID has SCDC. 0: nothing above 340 MHz. |
| `UsbcDp` | 0 | 1, on an HDMI boot with `HdmiHpd` 3: a monitor on USB-C (DisplayPort Alt Mode) as a second display. Needs the firmware option "USB-C DisplayPort (experimental)" too. RK3588: also as a third display next to the panel and HDMI (HdmiExtend). Board-tested on the RK3588 only. RK3588: 2 adds hot-plug with woa-rockchip's `rkusbcpd` (board-tested). [USBC-DP.md](USBC-DP.md). |
| `HwCursor` | 0 | RK3576 and RK3588: 1 the VOP2 draws the mouse pointer ([CURSOR-GAMMA.md](CURSOR-GAMMA.md)); where it cannot, Windows draws it. Add 2: colour pointers are already premultiplied. Add 4: SetPointerPosition's X/Y is the hot spot. Add 8: pointer rows come bottom first. TaishanPi 4M: runs without errors, the look of the pointer not checked yet; not run on the RK3576. |
| `VopGamma` | 0 | RK3576 and RK3588: 1 gamma ramps (Night light, calibration, DXGI) go to the port's gamma LUT. 3: also on an RK3576 VP0 the firmware set up. TaishanPi 4M: ramps load and reset without errors, the colours not checked yet; not run on the RK3576. |

### GPU clock, temperature, scheduling

Read at adapter start. Details in [PERF.md](PERF.md) and
[PERFDATA.md](PERFDATA.md).

| Name | Default | Meaning |
|---|---|---|
| `GpuClkHigh` | not set: 1 if the firmware reports the GPU rail at 775 mV or more, else 0 | 0: never above 600 MHz. 1: mainline operating points (702 MHz allowed). 2: the vendor's voltages for each level. |
| `GpuRailUv` | 0 | The rail in microvolts, measured another way (550000 to 900000). With a firmware reading too, the lower wins. It never turns `GpuClkHigh` on. |
| `GpuClk` | 0 | The stored start clock, `(parent << 8) \| divider`, written by `m5test clk <p> <d> keep`. 0: 702 MHz with `GpuClkHigh` on, else 594 MHz. |
| `GpuClkRestoreHoldSec` | 0 (90 s) | Seconds below 75 C before the clock comes back after a thermal drop, at most 3600. |
| `PerfTemp` | 0 | 1: `m5test prof` reads the temperature sensors even when the guard has not mapped them. |
| `PerfData` | 1 | 0: do not answer Task Manager's temperature and clock queries (WDDM 2.x). |
| `TimeSlice` | 0 | Time slice in ms with soft-stop preemption, at most 1000. 0: preempt only between DMA buffers. |
| `PollMs` | 1 | Job status poll period while work is in flight, 1 to 50. |
| `VsyncTimer` | 1 | The emulated vsync keeps the mode's own refresh period on a high-resolution timer. 0: a 16 ms timer, as before 2026-11-28. |
| `PreemptAnswer` | 1 | 0: ignore node-0 preemption requests at `TimeSlice` 0. For A/B tests only; it causes TDRs. |

### Mali-G610 (RK3588, `ACPI\RKCP7410`)

Read at adapter start. Details in [G610-M4.md](G610-M4.md).

| Name | Default | Meaning |
|---|---|---|
| `CsfGpu` | 1 | 0: the GPU stays off. The desktop is still copied to the screen; nothing renders. |
| `CsfHangTest` | 0 | 1: allows `m5test csf hang`, the TDR test. Read at each request. |
| `CsfIsolate` | 0 | 1: a GPU fault or hang restarts only the contexts of the process whose job was running; other apps and DWM keep their work. The engine reset keeps the firmware and fails over to a full adapter reset if the group does not stop. Board-tested on the TaishanPi 4M: FurMark kept running through three GPU hangs caused by another program. |
| `IgnorePmu` | 0 | 1: start the GPU even when the PMU says PD_GPU is off. |
| `G610Csg` | 0 | 1: dwm's work runs in a CS group of its own at a higher priority, everything else in the shared one (board-tested, recommended). 2: that, and preemption by suspending CS groups (set `EnablePreemption` 1 too): failed on the board, do not use. |
| `GpuClkR88` | 750 | The GPU clock in MHz set before the MCU boots, at most 750 (CPLL / 2); up to 600 a GPLL division. 0 leaves the firmware's clock (and `GpuDvfs` off). With `GpuDvfs` it is the top step. Not set and no GPU temperature readable (the firmware did not start the TSADC): the firmware's clock stays (`GpuClkR88NoTemp` 1). A value set here applies even then. If the temperature stops reading later, the clock drops to 198 MHz (`GpuClkR88SensorLost` 1). |
| `GpuDvfs` | 0 | 0: the clock stays at `GpuClkR88` (one drop to 594 MHz at 85 C). 1: load governor, steps 198/297/396/594/750 MHz up to `GpuClkR88`, under the temperature cap (one step down a second at 85 C, up below 83 C) and Windows' passive cooling. 2: the same caps, no load governor. Without a GPU temperature both stay off (`GpuDvfsOff` 10); a sensor that stops reading drops the clock to 198 MHz. [G610-M4.md](G610-M4.md#clock-at-run-time-gpudvfs) |

## Parameters (service key)

Read once per boot. Details in [WDDM2.md](WDDM2.md).

| Name | Default | Meaning |
|---|---|---|
| `WddmProbe` | not set (WDDM 2.0) | 0x1300: force WDDM 1.3. 0x2000 to 0x3100: a one-shot probe at that version (0x2400 is the Task Manager probe; on the RK3588 it is what shows the GPU temperature in Task Manager on 26100 and later). The driver deletes it when a probe falls back. |
| `WddmProbeKeep` | 0 | 1: no fallback for a probe. |
| `Wddm2Shape` | 0 | 0: physical mode with a copy paging node. 1: also GpuMmu caps and DDIs. |
| `Wddm2Budget` | 1 | 0: no segment budget group or application-target flags. |
| `Wddm2LocalBudget` | 1 | 0: the segment goes in the non-local budget group (bugcheck 0x7E). |
| `Wddm2PowerDdis` | 1 | 0: leave out CalibrateGpuClock and SetStablePowerState (dxgkrnl refuses the start). |
| `Wddm2RotOffset` | 1 | 0: leave out rotation Offset0 (bugcheck 0x113 or 0x1C). |
| `Wddm2AcquireHandle` | 1 | 0: use DxgkCbGetHandleData (black screen at 2.0). |
| `GpuMmuPtSegment` | 1 | Segment id for the page tables with `Wddm2Shape` 1. |
| `PagingMarker` | 1 | An 8-byte marker in paging DMA buffers at 2.x. 0: off. |
| `ProbeWatchdog` | 0 | 1: run the watchdog at 1.3 too (it always runs at 2.x). |
| `ProbeUart` | 0 | 1: one watchdog line a second on the UART. |
| `ProbeUartBase` | 0x2AD40000 | The UART's physical base. |
| `ProbeJournalMax` | not set | Lowers the journal limit (400 events, 1500 on a probe; never above 1500). |

The `Wddm2*`, `GpuMmuPtSegment` and `PagingMarker` switches exist to bisect
a failing start; leave them at their defaults.

The driver writes these itself; do not set them: `WddmProbeArmed`,
`WddmProbeConfirmed`, `WddmProbeFellBack`, `WddmProbeFellBackBuild`,
`WddmProbeFellBackBoot`, `WddmProbeFellBackReason`, `WddmProbeStage`,
`WddmProbeHardMisses`, `WddmProbeSoftMisses`, `WddmProbeLastMiss`,
`WddmProbeArmFailed`, `WddmProbeUnknown`, `ProbeBoots`, and the journal
under `Services\maliwddm\Probe\Boot<n>`.

## OpenCL

`HKLM\SOFTWARE\wddm-mali-g52`, read when a program loads OpenCL. Details in
[OPENCL.md](OPENCL.md).

| Name | Default | Meaning |
|---|---|---|
| `OpenCL` | 1 | 0: the platform has no Mali device. The environment variable `MALIKM_OPENCL=0` does it for one program. |
| `OpenCLSliceMs` | 50 | Mali-G610 only: a long kernel goes to the GPU in pieces of about this many ms (at most 1000), so that it does not hit Windows' GPU timeout. 0: never cut. `MALIKM_OPENCL_SLICE_MS` overrides it for one program. |

## Set by the INF

`HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Scheduler`,
`EnablePreemption` = 0. The INF also writes the UMD and OpenGL ICD names
(`UserModeDriverName`, `OpenGLDriverName` and their `Wow` forms) in the
adapter's key.

## Environment and files

For CI and debugging. When the kernel driver answers, the `D3D10UMD_UMD*`
variables are not read.

| Name | Meaning |
|---|---|
| `D3D10UMD_UMDDDI`, `D3D10UMD_UMDMSAA`, `D3D10UMD_UMDVIDEO`, `D3D10UMD_UMDFL11` | Stand-ins for the settings above when no kernel driver answers (CI). |
| `D3D10UMD_COPYBATCH` | Per-process override of `UmdCopyBatch`. |
| `D3D10UMD_VDEC_FAKE=1` | Build the decoder's register file and write a known pattern instead of decoding. |
| `D3D10UMD_VDEC_REGLOG=<file>` | Log every register file built. |
| `D3D10UMD_VDEC_ZEROCOPY=0` | Force the video copy path. |
| `D3D10UMD_VDEC_PATH` | `direct`: open `\\.\VDPU383` and not maliwddm; `kmd`: maliwddm only. Unset: maliwddm, else the device. |
| `D3D10UMD_NV12_ALIAS=0` | NV12 plane views are copies of the texture, not aliases of it. |
| `C:\mali\vdec-shared-copy` | Shared decoder textures (Chromium's) are copied into, not decoded into. |
| `C:\mali\dealloc-one` | Closed allocations are freed one `pfnDeallocateCb` each instead of all in one call. Slow; to compare. |
| `C:\mali\present-readback` | A window's blt present reads the frame back on the CPU instead of copying it on the GPU ([EDGE-PRESENT.md](EDGE-PRESENT.md)). Slow; to compare. |
| `C:\mali\open-write` | Surfaces opened from another process are listed as written. Freezes the session at the first flip model present; to compare. |
| `MALIKM_FAKE=1` | No device: the shim answers every call itself ([M3.md](M3.md)). 2 also logs each call. |
| `MALIKM_TRACE=1` | The shim logs every driver call. |
| `C:\mali\log` | The UMD log directory ([EDGE-PRESENT.md](EDGE-PRESENT.md#umd-log)); a file named `off` in it stops new logs. |
