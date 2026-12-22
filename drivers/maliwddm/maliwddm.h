/* SPDX-License-Identifier: GPL-2.0 */
/*
 * maliwddm: the WDDM 1.3 driver for the RK3576's Mali-G52 and its display
 * (milestone M5.2, docs/M5.2-PLAN.md). The display half is malidod's; the
 * GPU half is drivers/common/maligpu; this layer is what WDDM asks of a full
 * driver: allocations in one aperture segment mapped into the Mali MMU, one
 * engine node, submissions of job chains with fences.
 *
 * Shape and several WDDM details follow virtio-win's viogpu3d (BSD-3), the
 * one open WDDM driver with a Mesa d3d10umd user-mode side.
 */
#pragma once
#include <ntddk.h>
#include <dispmprt.h>
#include <ntstrsafe.h>
#include "../common/maligpu.h"
#include "maliwddm_abi.h"
#include "csfgpu.h"
#include "rotate.h"
#include "hdmi_calc.h"
#include "thermal_calc.h"
#include "gpuclk_calc.h"
#include "r88dvfs_calc.h"
#include "rk_usbc_port.h"
#include "perfdata_calc.h"
#include "scale.h"
#include "dual_calc.h"
#include "dp_calc.h"
#include "rk3568_calc.h"
#include "rk3588_hdmi_calc.h"
#include "rk3588_dp_calc.h"
#include "vop2x_calc.h"

/* The adapter's own power and ACPI target (video.h; dispmprt.h has it in newer WDKs). */
#ifndef DISPLAY_ADAPTER_HW_ID
#define DISPLAY_ADAPTER_HW_ID   0xFFFFFFFFu
#endif

#define MW_TAG                  'dwlM'
#define MW_SEGMENT_ID           1           /* the aperture segment */
#define MW_SEGMENT_SIZE         (1024ULL * 1024 * 1024)
#define MW_QUEUE_DEPTH          16          /* submissions the KMD holds */

/* 1: a render-only adapter (no VidPN sources or children; another device's
 * display-only driver keeps the screen). 0: a full adapter, display and
 * render on GPU0.
 *
 * Render-only is the WDDM pairing for a separate display device, but on
 * this ACPI GPU it never got past StartDevice: dxgkrnl reported the adapter
 * as a POST device (adapter type 0x9) and refused it with
 * STATUS_GRAPHICS_INVALID_DRIVER_MODEL whatever the DSDT order, resources,
 * INF class or caps (WinPE runs 5-11). A full adapter started (run 6 on the
 * installed Windows); it was black there only because DWM cannot render
 * through WARP, and WinPE has no DWM. */
#ifndef MW_RENDER_ONLY
#define MW_RENDER_ONLY          0
#endif
#define MW_W2(x)                L##x
#define MW_W(x)                 MW_W2(x)

/* ---- objects ---- */

typedef struct _MW_ALLOCATION {
    SIZE_T Size;
    ULONG Pages;
    ULONG Flags;                /* MW_ALLOC_* */
    ULONG64 GpuVa;              /* reserved at creation, fixed for life */
    BOOLEAN Mapped;             /* resident: pages mapped at GpuVa */
    /* Standard allocations (primary, shadow, staging) the runtime creates. */
    UINT Width, Height, Pitch;
    D3DDDIFORMAT Format;
    /* While mapped: the backing pages VidMm handed MAP_APERTURE_SEGMENT,
     * which is how a present reaches the pixels on the CPU. */
    PMDL Mdl;
    ULONG MdlPage;
    /* A primary the display controller can read: its IO address while it
     * is mapped (scanout.c), else 0. */
    ULONG ScanIova;
    /* memory.c's accounting: the per-process entry (index + 1, 0 none)
     * and whether the allocation is counted as resident. */
    ULONG MemSlot;
    BOOLEAN MemResident;
    /* The pages MAP_APERTURE_SEGMENT mapped from Mdl (all of them, or the
     * allocation is not exported), and the zero-copy export of the
     * allocation to the video decoder (vdecexport.c), under VdecLock. */
    ULONG MdlPages;
    struct _MW_VDEC_EXPORT *Vdec;
    /* Every allocation there is, in A->LiveAllocs under A->LiveLock, with
     * a number of its own. A present is carried out at SubmitCommand from
     * pointers taken at DxgkDdiPresent, and dxgkrnl had destroyed one of
     * them in between (bugcheck 0x7E in AllocationVa, 2026-11-27): the
     * present looks its allocations up here and pins them while it copies
     * (MwAllocPin). Destroying and unmapping wait for the pins. */
    LIST_ENTRY Live;
    ULONG64 Serial;
    volatile LONG Pins;
    /* The CPU's view of the pages from MdlPage on (MwAllocKva), through an
     * MDL of the driver's own: VidMm's MDL is never mapped, since a system
     * mapping recorded in it (MmGetSystemAddressForMdlSafe) outlives our
     * use of it and is released by whoever frees that MDL, by its size
     * then. Made on first use, released with the pages (MwAllocNoPages)
     * or at destruction (MwAllocKvaRelease). */
    struct _MW_ALLOC_KVA *volatile Kva;
    /* dxgkrnl's shared primary: the refresh rate it was created with
     * (memory.c, DescribeAllocation reports it); 0/0 for any other. */
    ULONG RefNum, RefDen;
} MW_ALLOCATION;

/* One process's GPU memory (memory.c). Pid 0 is a free entry. */
typedef struct _MW_MEM_SLOT {
    volatile LONG64 Pid;
    volatile LONG64 Bytes, ResidentBytes, PeakBytes;
    volatile LONG Count, ResidentCount, Creates;
} MW_MEM_SLOT;

typedef struct _MW_ADAPTER MW_ADAPTER;

/* GpuDvfs on the RK3588 (r88dvfs.c, r88dvfs_calc.h). The worker's Tick
 * owns everything but the fields marked otherwise. */
typedef struct _MW_R88DVFS {
    volatile LONG On;           /* the clock is this module's (GpuDvfs 1 or 2) */
    ULONG Mode;                 /* MW_DV_MODE_* */
    ULONG OffReason;            /* why not on (r88dvfs.c, GpuDvfsOff) */
    PUCHAR Cru;                 /* CLKSEL_CON158's page */
    unsigned long Pll[8];       /* Hz by mux value: GPLL, CPLL */
    MW_DV_STEP Steps[MW_DV_MAX_STEPS];
    ULONG N, Cur;
    volatile ULONG CurHz;       /* read by the performance queries */
    ULONG64 LastTick, LastBusy, LastTherm, LastTrace;
    ULONG Governor;             /* the load's step at the last sample */
    ULONG BusyPct;              /* busy share of the last sample */
    MW_DV_THERM Therm;
    BOOLEAN Guarded;            /* the TSADC runs */
    ULONG Switches, Ups, Downs, Foreign, ReadbackErrors, LastReadback;
    BOOLEAN TraceDirty;
    ULONG TracedSwitches;       /* Switches at the last trace asked for */
    /* Any thread, any time after AddDevice. */
    volatile LONG CoolPctPlus1; /* Windows' passive cooling, + 1; 0 never asked */
    volatile LONG CoolCalls, ActiveCalls;
    volatile LONG CoolingGiven;
    volatile LONG Stable;       /* DxgkDdiSetStablePowerState */
    volatile LONG NotD0;        /* the adapter is leaving D0: no switch */
} MW_R88DVFS;

/* A DDI's CPU time (MW_ESCAPE_PERF): updated with interlocked operations,
 * since several DDIs, and the same one on several contexts, run at once. */
typedef struct _MW_PROF {
    volatile LONG64 Calls, Ticks, MaxTicks;
} MW_PROF;

/* HDMI hot-plug (hdmi.c, the hardware; hpd.c, what Windows sees). All of it
 * is behind the HdmiHpd setting, a DWORD in Device Parameters. Without the
 * value: 3 on an HDMI boot, 0 when the firmware handed over a DSI panel
 * (MwHpdLevelFor, hdmi_calc.h).
 *   0  nothing here runs and nothing here is allocated
 *   1  sense only: HPD is polled and the EDID read over DDC, the results
 *      go to the registry; Windows is told nothing new
 *   2  report: on an HDMI boot the one child becomes hot-plug aware and its
 *      EDID is the one just read; no mode is ever set (a DSI boot as 1)
 *   3  mode set: the driver programs VOP2 VP0, the HDMI controller and the
 *      HDPTX PHY itself, so HDMI works when plugged after a DSI boot, and a
 *      different monitor gets its own timing; HDMI audio follows the link */
#define MW_EDID_MAX 512
#define MW_HDMI_MODES       48
#define MW_WIRE_DSI         1
#define MW_WIRE_HDMI        2

/* HdmiExtend (docs/DUAL-DISPLAY.md): the second VidPN source. Source 0 is
 * the adapter's own state as it always was (A->Fb, ScanAlloc, the copy
 * thread...); source 1, which exists only with HdmiExtend on a DSI boot,
 * keeps here what a source needs: its target, its framebuffer (the
 * firmware's for the panel, the reserved one for HDMI), the window it is
 * shown through, and its flips. Its flips are scanned out like source 0's
 * (scanout.c MwScan2Flip), copied by the copy thread when they cannot be,
 * and completed by the same emulated vsync (command.c). */
typedef struct _MW_SRC2 {
    BOOLEAN Active;             /* a committed path */
    BOOLEAN Visible;
    BOOLEAN OnRes;              /* its framebuffer is the reserved one */
    BOOLEAN OnDpRes;            /* UsbcDp: its framebuffer is DP's reserved one */
    ULONG Target;               /* MW_DUAL_PANEL or MW_DUAL_HDMI (UsbcDp: MW_DPX_HDMI or MW_DPX_DP) */
    UINT Width, Height;         /* the committed source mode */
    PHYSICAL_ADDRESS FbPa;
    PUCHAR FbVa;
    UINT FbW, FbH, FbPitch;
    SIZE_T FbSize;
    ULONG WinMst, WinCfg;       /* the window's YRGB_MST register and its port's CFG_DONE; 0 none */
    PHYSICAL_ADDRESS ScanAddr, ShownAddr;
    struct _MW_ALLOCATION *volatile ScanAlloc;
    volatile LONG FlipSeq, ShownSeq;
    volatile BOOLEAN Showing;   /* the window is on a primary, not on FbPa */
    volatile LONG CopyBusy;     /* the vsync DPC asked the copy thread for a copy */
    ULONG RefNum, RefDen;       /* the committed target mode's refresh rate */
    ULONG Flips, ScanFlips, Copies, CopySkips, NotMapped, Invisible, Vsyncs, ToFbs, Blts;
    ULONG VisOffs;              /* SetVidPnSourceVisibility FALSE calls (PerN_VisOff) */
} MW_SRC2;

/* UsbcDp (dp.c, dp_calc.h, docs/USBC-DP.md): DisplayPort over USB-C on VP1
 * next to HDMI on VP0, on an HDMI boot whose firmware entered DisplayPort
 * Alt Mode. Setting is the Device Parameter (0 by default); On says the DP
 * child and the second source were reported. With Setting 0 none of this
 * is used and nothing is mapped. */
/* One value of dp.c's readback (MwDpReadback): its trace name and value. */
#define MW_DP_RB_MAX 72
typedef struct _MW_DP_RBV {
    PCWSTR N;
    ULONG V;
} MW_DP_RBV;

typedef struct _MW_DP {
    BOOLEAN Setting, On;
    BOOLEAN Present;            /* the firmware's alt mode is there and the sink's DPCD answered */
    BOOLEAN Connected;          /* what Windows was last told */
    BOOLEAN Live;               /* VP1 and the link are running */
    PUCHAR Ctl, Pma, Grf;
    mwh_u8 Pad[4];              /* the PHY pads of DP lanes 0..3 (the RK3576 uses 0 and 1) */
    ULONG Child;                /* the DP child and VidPN target: MW_DPX_DP, on the RK3588 after the others */
    ULONG Lanes;                /* lanes trained: MW_DP_LANES on the RK3576; RK3588 2 or 4 (rk3588_dp_calc.h) */
    /* RK3588 (rk3588_dp_calc.h): this path, the firmware's lanes, GPLL and
     * CPLL as read at start, the overlay with Esmart1 on VP1, the dclk. */
    BOOLEAN R88;
    ULONG FwLanes, GpllKhz, CpllKhz, R88PortSel, R88LayerSel;
    ULONG DclkKhz;
    ULONG Starts, RbPending;    /* MwDpStart calls (RK3588); poll-thread readbacks left (DpRb2) */
    ULONG AuxResets, GoneMisses; /* RK3588: AUX block resets while the sink was gone, polls without it */
    ULONG AuxLast;              /* AUX_STATUS of the last transfer; bit 31: no reply event (GENERAL_INTERRUPT) */
    ULONG PollNt, PollPow;      /* the presence poll's AUX status, MwDpPowerBits */
    ULONG LastGoneAux, LastGoneNt, LastGonePow, LastGoneGrf, LastGoneHpd;
    /* RK3588: the last readback (MwDpReadback, HwLock), RbN values with
     * RbPrefix, until MwDpReadbackLog writes them out; RbN 0 none. */
    MW_DP_RBV Rb[MW_DP_RB_MAX];
    ULONG RbN;
    PCWSTR RbPrefix;
    /* UsbcDp 2 (usbcport.c): hot-plug with rkusbcpd. HotPlug keeps the DP
     * child when nothing was there at start; PhyHeld while rkusbcpd sets
     * the PHY up (no PMA access); Port is its last state (PortLock). */
    BOOLEAN HotPlug;
    PCALLBACK_OBJECT PortObj;
    PVOID PortReg;
    KSPIN_LOCK PortLock;
    RK_USBC_PORT_STATE Port;
    volatile LONG PortPending, PhyHeld;
    ULONG PortPhyGen, PortRetry, PortStarts, PhyPrepares, PhyBusy;
    volatile LONG PortCb[5];    /* callbacks received, by code 1..4 (0: other) */
    LONG PortCbLogged[5];
    UCHAR Dpcd[16];
    MW_DP_CAPS Caps;
    MW_DP_TRAIN Train;
    ULONG Rate;                 /* the trained rate, 0 none */
    ULONG RopllDone;
    MW_TIMING Wire;             /* what VP1 drives */
    UCHAR Edid[MW_EDID_MAX];    /* StateLock, as the HDMI EDID */
    ULONG EdidSize;
    MW_TIMING Modes[MW_HDMI_MODES];
    ULONG ModeCount;
    PUCHAR ResVa;               /* DP's own framebuffer, as Hdmi.ResVa (MwHpdReserve) */
    PHYSICAL_ADDRESS ResPa;
    SIZE_T ResBytes;
    BOOLEAN OnRes0;             /* source 0's framebuffer is this one */
    ULONG PollN, Misses, AuxFails, ModeSets, ModeSetFails, TrainFails, Changes;
} MW_DP;

typedef struct _MW_HDMI {
    ULONG Level;                /* the HdmiHpd setting */
    ULONG Source;               /* HdmiHpdSource: 0 IOC LEVEL_INT, 1 IOC PORT_LEVEL, 2 GPIO4_PC1 pad */
    ULONG PollMs, DebounceMs;
    BOOLEAN Audio;              /* HdmiAudio, on by default at level 3 */
    BOOLEAN Dsi;                /* the firmware's screen is the DSI panel */
    BOOLEAN Expose;             /* the HDMI child is reported hot-plug aware */
    BOOLEAN Switch;             /* level 3: the driver sets modes */
    BOOLEAN Default60;          /* HdmiDefault60: the preferred mode is the largest size at 60 Hz */
    BOOLEAN ScrambleSetting;    /* HdmiScrambling (default 1): modes above 340 MHz for a sink with SCDC */
    volatile BOOLEAN Scrambling; /* the mode on the wire is scrambled (hdmi.c) */
    ULONG ScrChecks, ScrLost, ScrRewrites, ScrSeen;
    ULONG64 NextScrCheck;
    ULONG HdmiChild;            /* the HDMI child's id: 0 on an HDMI boot, 1 next to the panel */
    ULONG Children;

    /* Registers, mapped by hdmi.c; Mapped has a bit for each. */
    PUCHAR Ioc, Gpio4, Vo0Grf, PhyGrf, Phy, Ctl, Cru, Pmu1Cru, Pmu, Vop;
    ULONG Mapped;

    /* The poll thread, and the two locks it shares with the DDIs. HwLock:
     * the controller (DDC and mode sets). StateLock: the EDID and modes.
     * Mutexes, not fast mutexes: the registry trace needs PASSIVE_LEVEL. */
    PKTHREAD Thread;
    KEVENT Wake;
    volatile LONG Stop;
    KMUTEX HwLock, StateLock;
    BOOLEAN Started;

    /* HPD, the poll thread's. Connected is what Windows was last told. */
    BOOLEAN Connected, SeenHigh, Last;
    ULONG Polls, Changes, LastRaw, Edges;
    ULONG64 LastEdge;           /* interrupt time of the last change of the raw level */

    /* What DDC returned (StateLock). */
    UCHAR Edid[MW_EDID_MAX];
    ULONG EdidSize;
    MW_SINK Sink;
    UCHAR BootEdid[128];
    BOOLEAN HaveBootEdid;
    MW_TIMING Modes[MW_HDMI_MODES];
    ULONG ModeCount;

    /* The firmware's timing (Fw), and for a DSI boot the panel's real one. */
    MW_TIMING FwTiming, Panel;
    BOOLEAN HavePanel;

    /* What VP0 drives now. */
    ULONG WireKind;
    MW_TIMING Wire;
    ULONG ActiveTarget;
    volatile LONG Busy;         /* a mode set is writing VOP2: no flips */

    /* HdmiDiag (hpd.c): 1 the VOP2's own colour bars on VP0 after a mode
     * set; 2 a test pattern in our framebuffer, and flips kept off it
     * (Hold). After each mode set the poll thread logs what the flips did,
     * at +3 s and +10 s (Chk1_*, Chk2_*), against Base*. */
    ULONG Diag;
    BOOLEAN Exclusive;          /* HdmiExclusive: the panel reported gone while HDMI is there */
    volatile LONG Hold;
    ULONG64 MsetTick;
    ULONG CheckStage;
    /* After the last mode set the poll thread writes Per_* every 5 s for
     * 2 min, then every 30 s; the first event after it that can blank the
     * screen is stamped here at any IRQL and logged as Blk_* (hpd.c). */
    ULONG64 NextPer;
    ULONG PerN;
    volatile LONG64 BlackTick;
    volatile LONG BlackWhy;
    BOOLEAN BlackLogged;
    volatile LONG VisOn, VisOff, RecFunc, IsSupCalls, EnumCalls, StatusCalls, DescCalls;
    volatile LONG LastFlipWH, LastFlipWhy;
    /* IsSupportedVidPn answers by reason (0 supported, 1..5 hpd.c), the
     * last VidPN of two paths (source and target of each, a byte apiece),
     * the first four visibility-off times after a mode set (ms since
     * boot), the vsync interrupt switches, and the bases of the counters
     * the snapshots report as deltas. */
    volatile LONG SupBy[8];
    volatile LONG Sup2Path;
    ULONG VisOffMs[4];
    volatile LONG VisOffN;
    volatile LONG IntOn, IntOff;
    ULONG BaseVsyncs, BasePresents, BasePresentFlips, BaseCreates, BaseDestroys, BaseVisOff;
    /* The refresh rate of the committed target mode, which primaries report
     * in DescribeAllocation at level 3 (0/0: none committed yet). */
    ULONG RefNum, RefDen;
    /* Who moved the window onto A->Fb last (MwScanToFb's callers): 1
     * visibility off, 2 a blt present to the primary, 3 the copy thread, 4
     * a primary unmapped, 5 an IOMMU fault, 6 scan-out switched off, 7 the
     * bugcheck screen. */
    volatile LONG ToFbFrom;
    /* Primaries and presents, for the snapshots. */
    volatile LONG PrimCreates, LastPrimWH, LastPrimPitch, Describes, LastDescWH, LastDescRef;
    volatile LONG PresentBltsH, PresentFillsH, LastPresentFlags, LastPresentDstWH, LastPresentSrcWH;
    ULONG SharedPrimRefNum, SharedPrimRefDen;
    /* The same for each VidPN source (by its VidPnSourceId, not through
     * the swap): the rate dxgkrnl last created that source's shared
     * primary with, 0/0 none yet. DescRefFixes: primaries described at a
     * rate other than the committed target's (dual_calc.h MwDescRefPick),
     * Per_DescRefFix. */
    ULONG PrimRefNum[MW_DUAL_SOURCES_MAX], PrimRefDen[MW_DUAL_SOURCES_MAX];
    volatile LONG DescRefFixes;
    /* A->Fb/FbVa/FbSize change under the CPU writers that do not take
     * CopyLock (a blt present at submission, which can be above
     * PASSIVE_LEVEL, and the clear at visibility off): they count
     * themselves in FbUsers and stay out while FbSwitch is set, and UseFb
     * (hpd.c) waits for them to leave before it changes the three. */
    volatile LONG FbUsers, FbSwitch, FbSkips;
    ULONG BaseFlips, BaseScanned, BaseCopies, BaseNotMapped, BaseInvisible, BaseMismatch, BaseMaps, BaseScanFlips;
    ULONG LastSup, LastEnum, Commits;

    /* The firmware's framebuffer, and the one the driver scans out after a
     * mode set of its own (contiguous, below 4 GB, identity-mapped in the
     * VOP2 IOMMU like the firmware's; scanout.c). */
    DXGK_DISPLAY_INFORMATION FwFb;
    PUCHAR FwFbVa;
    SIZE_T FwFbSize;
    PUCHAR ResVa;
    PHYSICAL_ADDRESS ResPa;
    SIZE_T ResBytes;
    ULONG ResMaxPixels;
    BOOLEAN OnRes;

    ULONG ModeSets, ModeSetFails, Restores, RestoreOks;

    /* HdmiExtend (hpd.c, dual_calc.h). ExtendSetting is the setting as read
     * (0 by default); Extend says two sources were reported, which takes a
     * DSI boot at level 3 with the panel's timing known. PanelVp is the
     * port the panel is on (MW_PANEL_*): VP0 except while both outputs are
     * in use. With Extend off none of this is used. */
    BOOLEAN ExtendSetting, Extend;
    ULONG PanelVp;
    ULONG DualCommits, DualFails, LastDualSup, LastDualSup3;
    /* Dual_SupRing* / Dual_ComRing* (hpd.c SupRing): words written, the last one. */
    ULONG SupRingN, LastSupRing, LastSupRingX, ComRingN;
    /* hpd.c IndicateOne: connects and disconnects told per child (Ind_Child*);
     * MwHpdEnumVidPnCofuncModality's failures (Dual_EnumFails). */
    ULONG IndConn[4], IndDisc[4];
    ULONG EnumFails;
    ULONG Sup3N, LastSup3W, LastSup3X;  /* Dual_Sup3* */
    volatile LONG DescNoId, DescAmbig, DescBySrc[3];   /* Per_SrcOf* (MwDualSourceOfAlloc) */
    MW_SRC2 S2;
    /* RK3588 UsbcDp next to HdmiExtend (a DSI boot): source 2, DP's. With
     * Sources3 FALSE it is never used. */
    MW_SRC2 S3;
    BOOLEAN Sources3;

    MW_DP Dp;

    /* RK3566/RK3568 (rk356x.c), behind MK_SOC_CAP_RK3568_DISPLAY and the
     * Rk356xDisplay setting (on by default; 0: the firmware framebuffer
     * and CPU copies, as before). R68 says this path runs; then hdmi.c's
     * functions are rk356x.c's. R68Dsi: the firmware lit a DSI panel, on
     * port R68PanelVp; HDMI then gets Smart0 on VP0 (R68HdmiEsmart, the
     * R68_ESMART index: Esmart0 on an HDMI boot, Smart0 next to a panel). */
    BOOLEAN R68, R68Dsi;
    BOOLEAN R68Iommu;           /* Rk356xIommu (default 0): scan-out through the VOP2 IOMMU */
    ULONG R68PanelVp, R68HdmiEsmart, R68Mix, R68Version, R68PhyType;
    PUCHAR R68Vop, R68Hdmi, R68Cru, R68PmuCru, R68Grf;
    /* What the firmware's enabled windows read when the driver starts
     * (rk356x.c WindowsAtStart): each entered at its own address in the
     * VOP2 IOMMU by MwScanStart, with a guard after it. */
#define MW_R68_WINS 6
    ULONG R68WinPa[MW_R68_WINS], R68WinBytes[MW_R68_WINS];
    ULONG R68Wins;

    /* RK3588 (hdmi.c, rk3588_hdmi_calc.h, docs/HDMI-HPD.md): only with
     * HdmiHpd set to 1 or more; with it unset or 0 nothing of this runs
     * and nothing is mapped. R88 says this path runs. The firmware drives
     * one output on VP2 (R88FwKind, MW_R88_FW_*); HDMI is driven on VP2
     * through the firmware's window (R88Win, Esmart0..3). R88Port is the
     * HDMI port in use (0 HDMI0, 1 HDMI1), R88Fixed when Rk3588HdmiPort
     * pins it. H->Ctl, Phy and PhyGrf point at R88Port's blocks. R88Snap:
     * what the firmware left on VP2, written back for the panel. */
    BOOLEAN R88, R88Dsi, R88Fixed;
    ULONG R88FwKind, R88FwPort, R88Port, R88Win, R88Switches;
    ULONG R88IfEn, R88IfCtrl;   /* what DSP_IF_EN and DSP_IF_CTRL hold now */
    /* HdmiExtend (DSI boot): HDMI on R88HdmiVp (VP2 without it, VP0 with
     * it) through R88ExtWin; R88MixPortSel/LayerSel the overlay that puts
     * R88ExtWin on VP0 (MwR88DualMix), R88MixOn once it is written,
     * R88DualWhy MW_R88_DUAL_* (0xFF: not a DSI boot). */
    ULONG R88HdmiVp, R88ExtWin, R88DualWhy, R88MixPortSel, R88MixLayerSel;
    BOOLEAN R88MixOn;
    BOOLEAN R88PanelD3;         /* Windows has the panel's child powered down (MwHpdChildPower) */
    /* RK3588 with the panel: the VidPN source the panel is on, swapped
     * with source 0 inside the driver (MwSrcIn), so that the panel always
     * has source 0's rotation, copies and presents. 0: no swap. */
    ULONG SrcSwap, SrcSwapNext;
    /* HdmiDuplicate (RK3588 with the panel, default 0): Duplicate, the
     * panel and HDMI or DP on one source. Clone while it runs: CloneTgt
     * shows the panel's desktop upright (CloneW x CloneH, copied by
     * MwHpdCloneCopy into CloneVa, CloneFbPitch bytes a line) scaled by
     * its window (CloneScl) to CloneT. */
    BOOLEAN DupSetting;
    /* PanelEdid (dual_calc.h MwPanelEdid): the panel child's EDID, built at
     * start; PanelEdidSize 0 reports none (STATUS_MONITOR_NO_DESCRIPTOR). */
    UCHAR PanelEdid[128];
    ULONG PanelEdidSize;
    volatile BOOLEAN Clone;
    ULONG CloneTgt;
    BOOLEAN CloneWinOn;         /* CloneTgt's window still scales the clone (CloneStart until unscaled) */
    UINT CloneW, CloneH, ClonePanelW, ClonePanelH;
    PUCHAR CloneVa;
    ULONG ClonePa, CloneFbPitch;
    SIZE_T CloneBytes;
    MW_TIMING CloneT;
    MW_R88_SCL CloneScl;
    volatile LONG CloneCopies, CloneSkips;
    ULONG CloneVsyncs;          /* vsyncs reported on CloneTgt (command.c SyncVsync) */
    ULONG LastRotOffer;         /* Dual_RotOffer, logged when it changes */
    ULONG LastRotOffer1;        /* Dual_RotOffer1, the same for the other targets */
    ULONG LastUpdPath;          /* Upd_Path, logged when it changes */
    PUCHAR R88Ctl[2], R88Phy[2], R88PhyGrf[2], R88VopGrf;
    struct {
        ULONG DspCtrl, MipiCtrl, ColorBar, ClkCtrl, PreScan, PostHAct, PostVAct, PostScl, PostSclCtrl;
        ULONG HTotalHsEnd, HActStEnd, VTotalVsEnd, VActStEnd, LineFlag;
        ULONG IfEn, IfCtrl, Clksel112;
        ULONG WinCtrl, WinVir, WinAct, WinDsp, WinSt;
    } R88Snap;
} MW_HDMI;

typedef struct _MW_DEVICE {
    MW_ADAPTER *Adapter;
    /* Made by dwm.exe: on a CSF Mali with G610Csg 1 or 2 its contexts'
     * work goes to the high-priority group (csfgpu.h, docs/G610-M4.md). */
    BOOLEAN HighPriority;
    /* The video decoder's session for this device (vdecproxy.c), opened at
     * its first MW_ESCAPE_VDEC_CALL; under the adapter's VdecSessGate.
     * Vdec981: the RK3588 AV1 decoder's (VDEC_KMD_VERSION_VPU981). */
    struct _MW_VDEC_SESSION *Vdec;
    struct _MW_VDEC_SESSION *Vdec981;
} MW_DEVICE;

typedef struct _MW_CONTEXT {
    MW_DEVICE *Device;
    /* A submission of this context that was preempted part way (TimeSlice,
     * command.c): its commands, the one to resume at and where in it. The
     * scheduler resubmits it with a new fence; the first submission of the
     * context after that, if it carries the same commands, continues from
     * here instead of running again from the start. ResumeGen is the
     * adapter's ResetGen when this was saved: a reset makes it stale. */
    BOOLEAN ResumeValid;
    ULONG ResumeGen;
    ULONG ResumeCount, ResumeNext;
    ULONG64 ResumeTail;
    MW_COMMAND ResumeCommands[MW_MAX_COMMANDS];
} MW_CONTEXT;

/* What a DMA buffer carries, kept in its private data by Render and found
 * there again by SubmitCommand. */
/* A present the CPU carries out at submission (step d): a blt or a colour
 * fill into the primary (the POST framebuffer) or another allocation. */
#define MW_PRESENT_NONE         0
#define MW_PRESENT_BLT          1
#define MW_PRESENT_FILL         2
#define MW_MAX_RECTS            16

typedef struct _MW_PRESENT_OP {
    ULONG Kind;
    ULONG Color;
    ULONG Rotate;               /* degrees to rotate into the framebuffer (rotate.h), 0 none */
    MW_ALLOCATION *Src, *Dst;
    ULONG64 SrcSerial, DstSerial;   /* MW_ALLOCATION.Serial at DxgkDdiPresent */
    RECT SrcRect, DstRect;
    ULONG NumRects;             /* 0: DstRect alone */
    RECT Rects[MW_MAX_RECTS];   /* destination sub-rectangles */
} MW_PRESENT_OP;

typedef struct _MW_DMA_PRIVATE {
    ULONG Count;
    ULONG Reserved;
    MW_COMMAND Commands[MW_MAX_COMMANDS];
    MW_PRESENT_OP Present;
} MW_DMA_PRIVATE;

/* A submission the hardware works through, one job chain at a time. */
typedef struct _MW_SUBMISSION {
    ULONG FenceId;
    ULONG Count, Next;          /* commands, and the next one to start */
    MW_COMMAND Commands[MW_MAX_COMMANDS];
    /* TimeSlice (command.c): the context it came from (NULL for paging),
     * where the command Next is to start if it was stopped part way (0:
     * at its Jc), when it was submitted, whether a chain of it has started,
     * and whether it arrived while another context's chain was running. */
    struct _MW_CONTEXT *Ctx;
    ULONG64 ResumeTail;
    ULONG64 SubmitTick;
    BOOLEAN Started, BehindOther;
    ULONG Info;                 /* MW_SUB_*, for the TDR snapshot */
} MW_SUBMISSION;

/* One TDR as the job layer saw it (command.c, TdrSnap). Times in ms
 * before the reset; 0xFFFFFFFF: never. */
#define MW_TDR_SNAPS 4
typedef struct {
    ULONG Node;                 /* 0 3D, 1 copy, 0xFFFFFFFF adapter-wide */
    ULONG Running, Slot, RunMs; /* a chain on the GPU, its slot, for how long */
    ULONG JsStatus, JsHeadLo, JsTailLo, JobRaw, JobPending;
    ULONG QCount, HeadFence, HeadNext, HeadCount, HeadStarted, HeadAgeMs;
    ULONG LastSubmitted, LastCompleted;
    ULONG SinceDoneMs, SinceChainEndMs, SinceIsrMs, SincePollMs, SinceSubmitMs;
    ULONG PreemptPending, PreemptMs, StopAsked, StopMs;
    ULONG GpuClk, MilliC, JobsDone, ClkPending;
    /* Whether dxgkrnl was told (2026-11-25: TDRs with everything done).
     * NotifyPending: a DMA_COMPLETED notified and no DPC since; the last
     * one notified, on which node; the copy node's fence; the vsync and
     * the flips a vsync has not reported yet. */
    ULONG SinceDpcMs, NotifyPending, LastNotifiedFence, LastNotifiedNode;
    ULONG CopySubmits, CopyFence, VsyncOn, SinceVsyncMs;
    ULONG FlipsUnreported, SinceFlipMs, SourceVisible;
    /* Preemption (2026-11-25: dxgkrnl forces one when a context overstays
     * its switch deadline, whatever EnablePreemption says; command.c).
     * Node-0 requests seen, DMA_PREEMPTED sent for node 0, the last
     * request's age and fence, node-1 requests; node-0 submissions and
     * DMA_COMPLETED notifications. */
    ULONG PreemptCalls, PreemptAnswered, SincePreemptMs, LastPreemptFence, CopyPreempts;
    ULONG Node0Submits, Node0Notifies;
    /* The last MW_SUB_LOG node-0 submissions, newest first: fence, what it
     * was (MW_SUB_*), ms since it was submitted and since it was notified
     * complete (0xFFFFFFFF: not notified). */
    ULONG Sub[8][4];
} MW_TDR_SNAP;

#define MW_SUB_LOG 8
#define MW_SUB_CHAINS   0x000000FFu     /* job chains */
#define MW_SUB_PRESENT  0x00000100u     /* carried a present (done on the CPU) */
#define MW_SUB_PAGING   0x00000200u
#define MW_SUB_NOPRIV   0x00000400u     /* no private data of ours */
typedef struct {
    ULONG Fence, Info;
    ULONG64 SubmitTick, DoneTick;
} MW_SUB_REC;

/* The VOP2 hardware cursor and gamma LUT (vop2x.c, vop2x_calc.h,
 * docs/CURSOR-GAMMA.md), behind HwCursor and VopGamma (both 0 by
 * default). Per driver source (MwSrcIn): its cursor and its ramp. Lock
 * (after Hdmi.HwLock when both are held) guards all of it. */
#define MW_VX_SOURCES   3u
typedef struct _MW_VX_CUR {
    BOOLEAN Shape;              /* a shape is in Buf, the hardware draws it */
    BOOLEAN Visible;            /* SetPointerPosition's Visible */
    BOOLEAN On;                 /* the window is on now */
    BOOLEAN Pending;            /* a change waits for the hardware (a mode set had it) */
    LONG X, Y, XHot, YHot;
    ULONG Buf, Shown;           /* the buffer with the newest shape, the one the window reads */
    ULONG Vp, Esmart, Prim, Layer; /* bound: port (0xFF none), cursor window, the primary's, the layer */
    ULONG Ctrl;                 /* REGION0_CTRL without EN */
    UINT ScrW, ScrH;
    MW_CUR_PLACE Placed;
} MW_VX_CUR;
typedef struct _MW_VX_GAM {
    BOOLEAN Want;               /* a ramp that is not the identity */
    BOOLEAN Pending;
    ULONG Vp;                   /* the port the LUT is on, 0xFF none */
    ULONG Type;
    ULONG Lut[MW_GAM_LEN];
} MW_VX_GAM;
typedef struct _MW_VX {
    BOOLEAN Soc;                /* the RK3576's or the RK3588's VOP2 */
    BOOLEAN BufMapped;          /* MwScanStart entered the buffers */
    ULONG CurSetting, GamSetting;
    PUCHAR BufVa;
    PHYSICAL_ADDRESS BufPa;
    SIZE_T BufBytes;
    KMUTEX Lock;
    MW_VX_CUR C[MW_VX_SOURCES];
    MW_VX_GAM G[MW_VX_SOURCES];
    ULONG WinOwner[4];          /* Esmart n: source + 1 using it for a cursor, 0 none */
    ULONG WinUsed;              /* bit n: Esmart n has been a cursor window */
    ULONG Base[3];              /* VP_DSP_CTRL the driver last wrote whole (MwVxVpOn) */
    BOOLEAN BaseKnown[3];
    ULONG LastNoWin, LastWhy, LastGam, DxgiPoints;
    ULONG Binds, Moves, Shapes, Refused, Deferred, GamLoads, Ramps, VpOns, Commits;
} MW_VX;

struct _MW_ADAPTER {
    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxgk;
    ULONG64 Seen;               /* DDIs already traced (see MwRet) */
    ULONG64 Entered;            /* DDIs whose first entry is traced */
    ULONG CallOrder;

    /* Display: the firmware's framebuffer, as malidod. */
    DXGK_DISPLAY_INFORMATION Fb;
    PUCHAR FbVa;
    SIZE_T FbSize;
    BOOLEAN SourceVisible, PathActive;

    /* The monitor's EDID as the firmware read it (GPU0.EDID in the DSDT),
     * EdidSize 0 when the firmware has none (display.c). */
#define MW_EDID_MAX 512
    UCHAR Edid[MW_EDID_MAX];
    ULONG EdidSize;
    /* The firmware's timing, which the target mode reports: from the
     * EDID's detailed timing of the framebuffer's size if there is one,
     * else made up around the framebuffer's size. */
    ULONG TimingTotalW, TimingTotalH;
    ULONG TimingPixelRate;
    /* Source modes smaller than the firmware's, for the VOP2's Esmart0
     * window to scale up to the firmware's timing (scale.h, setting
     * ScaledModes, on by default; docs/DISPLAY-MODES.md). Modes[0] is the
     * firmware's size. SrcWidth and SrcHeight are the committed source
     * mode: the size primaries have. Equal to Fb.Width and Fb.Height unless
     * a smaller mode is committed.
     *
     * The window (scanout.c, MwScanScale): Scaled says Esmart0 is not the
     * firmware's window now; then ScrW x ScrH is what it reads, from the
     * top left of the framebuffer or from a primary of that size, and
     * ScrHow the scaling (MW_SCL_*). Everything that draws into the
     * framebuffer for the screen (the flip copy, presents, rotation, the
     * bugcheck screen) draws ScrW x ScrH there (MwScrW, MwScrH). WinVir is
     * the stride Esmart0 was last given, in 32-bit words. */
    BOOLEAN ScaledModes;
    UINT SrcWidth, SrcHeight;
    MW_SCL_SIZE Modes[MW_SCL_MAX_MODES];
    ULONG ModeCount;
    volatile BOOLEAN Scaled;
    volatile UINT ScrW, ScrH, ScrHow;
    ULONG WinVir;
    ULONG SclApplied, SclFlips;
    BOOLEAN SclResume;
    /* The committed path's content rotation in degrees, counter-clockwise:
     * 0, 90, 180 or 270 (display.c). The source mode and the primaries keep
     * the panel's own size whatever it is; DWM draws its desktop already
     * rotated into them, and the driver rotates only what Windows hands it
     * unrotated (MwFlipDegrees, a Rotate present, the bugcheck screen).
     * RotateFlips (setting, off): a flip at 180 degrees is to be rotated by
     * the driver too, for the case that DWM turns out not to do it. */
    volatile ULONG RotDeg;
    BOOLEAN RotateFlips;
    ULONG RotFlipCopies, RotPresents;

    /* The backlight of a MIPI DSI panel (backlight.c): its PWM channel,
     * mapped from GPU0's second memory resource, which the firmware adds
     * only when the screen it hands over is a lit DSI panel. BlVa NULL: no
     * such resource, and the output is reported as HDMI. Duties are in
     * cycles of the PWM clock; BlLevel is Windows' level in percent (the
     * firmware's until Windows sets one). BlLock guards the rest. */
    PUCHAR BlVa;
    ULONG BlMapSize;            /* what MmMapIoSpaceEx mapped at BlVa */
    BOOLEAN BlPwmV2;            /* RK3588: Rockchip PWM v2 channel, not PWM v4 */
    ULONG BlPeriod, BlDuty, BlTarget, BlFrom, BlTick;
    UCHAR BlLevel;
    BOOLEAN BlSmooth, BlOff;
    KSPIN_LOCK BlLock;
    KTIMER BlTimer;
    KDPC BlDpc;
    ULONG BlSets, BlRamps;

    /* GPU. MmuLock serialises the address allocator and the page tables. */
    MK_GPU Gpu;
    FAST_MUTEX MmuLock;
    BOOLEAN GpuUp;
    /* The Mali-G610 (CSF, MK_SOC_CAP_CSF; docs/G610-M4.md): the malicsf core
     * behind csfgpu.h runs the GPU, not Gpu above (whose VA allocator alone
     * is used). NULL on a job-manager Mali, and while the GPU is off. */
    MW_CSF *Csf;
    /* G610Csg (docs/G610-M4.md, StartDevice): 0 one CSG for everyone, 1 a
     * second at a higher priority for dwm's contexts, 2 that and
     * preemption by CSG suspend. */
    ULONG CsfCsg;
    /* G610Csg 2: the serial (MwCsfPreempt) of the newest node-0 request
     * and of the last one the worker finished; interrupt level. */
    ULONG CsfPreemptAsked, CsfPreemptServed;

    /* Submissions, shared with the ISR (DxgkCbSynchronizeExecution). */
    MW_SUBMISSION Queue[MW_QUEUE_DEPTH];
    ULONG QHead;                /* ring; QHead is the one running */
    volatile ULONG QCount;
    BOOLEAN Running;            /* a job chain of Queue[QHead] is on the GPU */
    BOOLEAN NeedDpc;            /* a fence completed: queue the DPC */
    ULONG RunningSlot;
    ULONG64 JobStart;           /* interrupt time the running chain started */
    ULONG LastSubmittedFence, LastCompletedFence;
    ULONG JobsDone, JobsFailed, JobsTimedOut, ChainFlag;
    ULONG LastJsStatus, LastFaultStatus;
    ULONG64 LastFaultAddress;

    /* Polls the job status while work is in flight (command.c). */
    KTIMER PollTimer;
    KDPC PollDpc;
    volatile LONG PollArmed;
    volatile BOOLEAN Stopping;
    BOOLEAN Stopped;            /* MwAdapterStop has run since StartDevice (adapter.c) */

    /* VSync, emulated (command.c): the scanout is the firmware framebuffer,
     * which raises no interrupt, but DWM paces every frame on CRTC_VSYNC
     * and its flips complete only on one. ScanAlloc is the primary
     * SetVidPnSourceAddress last made current; ShownAlloc the one whose
     * pixels were last copied to the framebuffer. */
    KTIMER VsyncTimer;
    KDPC VsyncDpc;
    volatile LONG VsyncOn;
    /* VsyncTimer 1 (default): a high-resolution timer at the committed
     * mode's own period (vsync_calc.h) instead of VsyncTimer's 16 ms. */
    PEX_TIMER VsyncEx;
    ULONG VsyncMode;            /* setting VsyncTimer: 0 the 16 ms KTIMER, 1 the mode's rate */
    volatile LONG64 VsyncArmed; /* the period armed, 100 ns; 0 none */
    volatile LONG VsyncInCb;    /* ExTimer callbacks running, for the stop */
    volatile LONG VsyncRearms;
    LONGLONG VsyncBase, VsyncN; /* interrupt time of tick 0, ticks since */
    ULONG VsyncLate;            /* ticks found already due, skipped */
    PHYSICAL_ADDRESS ScanAddr;
    struct _MW_ALLOCATION *volatile ScanAlloc;
    struct _MW_ALLOCATION *ShownAlloc;
    /* Every flip, including one to the allocation already on screen: its
     * contents have changed, which is the point of flipping to it. */
    volatile LONG FlipSeq;
    volatile LONG ShownSeq;
    /* The copy runs on a thread of its own (command.c), not in the vsync
     * DPC: at 2560x1440 it took about 50 ms, and for that long the timer
     * missed its ticks and nothing else ran on that processor. The thread
     * holds CopyLock while it reads a primary; freeing or unmapping an
     * allocation takes it too. ShownAddr is the address of the flip whose
     * pixels are on the screen, which is what a vsync reports. With no
     * thread the DPC copies as before. */
    /* Scan-out by the VOP2 through its IOMMU (scanout.c). */
#define MW_SCAN_SLOTS 6
#define MW_SCAN_SLOTS_MAX 10    /* HdmiExtend: two sources' primaries */
    PUCHAR VopVa;
    /* The SoC's VOP2 for scanout.c (MwScanStart): where it is, how much is
     * mapped, its two IOMMU instances, and the first IO address of the slots. */
    ULONG VopPa, VopMapSize, VopMmu0, VopMmu1, ScanIovaBase;
    PVOID ScanTables;
    PHYSICAL_ADDRESS ScanTablesPa;
    ULONG ScanTablesUsed, ScanTablesTotal, ScanSlotBytes;
    struct _MW_ALLOCATION *ScanSlot[MW_SCAN_SLOTS_MAX];
    ULONG ScanSlotCount;        /* MW_SCAN_SLOTS, or MW_SCAN_SLOTS_MAX with HdmiExtend */
    /* Source 0's window: its YRGB_MST register and its port's CFG_DONE.
     * Esmart0 on VP0 always, unless HdmiExtend has the panel on VP2 and
     * source 0 is the panel's (Esmart1). */
    ULONG Win0Mst, Win0Cfg;
    ULONG Win0Vir;              /* the window's VIR register (Esmart0's but on the RK3588) */
    BOOLEAN ScanR88;            /* RK3588: the VOP2 at 0xFDD90000, the firmware's window (scanout.c) */
    BOOLEAN ScanReady, ScanPaging;
    volatile BOOLEAN ScanShowing;
    volatile LONG ScanOn;
    ULONG ScanFlips, ScanMaps, ScanToFbs, ScanMismatch, ScanNoSlot, ScanFaults, ScanFaultAddr;
    /* The ScanOut setting as read at the start (on unless it is 0), scan-out
     * to be turned on again when the adapter is back in D0, IOMMU faults
     * that turned it off (MwScanCheck), and the last primary refused for
     * its size, to compare with the framebuffer's. */
    BOOLEAN ScanSetting, ScanResume;
    ULONG ScanAutoOff;
    /* RK3566 (scanout.c R68FaultCheck): translation turned off after
     * faults, pages entered at a fault, the first fault (address, status
     * with the instance in bit 31, our entry for it) and the last's entry. */
    ULONG ScanPagingOffs, ScanFixes;
    ULONG ScanFault0Addr, ScanFault0Status, ScanFault0Pte, ScanFaultPte;
    ULONG ScanLastW, ScanLastH, ScanLastPitch;
    /* Which way each flip went (MwSetVidPnSourceAddress): scanned out there,
     * or left to the copy, and why (MwScanWhy). */
    ULONG FlipsScanned, WhyScanOff, WhyNotMapped, WhyRotated, WhyInvisible;
    ULONG LastPath;             /* the last flip shown: 1 scanned out, 2 copied, 3 copied and turned */
    ULONG64 CopyBytesAvoided;
    ULONG64 FlipCallTicks, FlipCallMaxTicks;
    ULONG64 FlipIntervalTicks, FlipIntervalMaxTicks;
    ULONG FlipIntervals;
    /* Flip to the vsync that reports it shown: ShownFlipTick is the flip
     * time of the flip now on the screen, ReportedSeq the last one a vsync
     * has reported. */
    volatile ULONG64 ShownFlipTick;
    LONG ReportedSeq;
    ULONG FlipShows;
    ULONG64 FlipShowTicks, FlipShowMaxTicks;
    ULONG64 PresentBltBytes;
    /* The user-mode drivers' reports (MW_ESCAPE_UMD, adapter.c): sums, and
     * by process, under UmdLock. */
    FAST_MUTEX UmdLock;
    ULONG UmdReports;
    MW_UMD_COUNT Umd[MW_UMD_KINDS];
    MW_UMD_PROC UmdProc[MW_UMD_PROCS];
    ULONG UmdProcNext;
    ULONG GpuClk;               /* (parent << 8) | divider last written here; 0 the firmware's */
    /* Clocks above 600 MHz (adapter.c, GpuClkWrite): the GpuClkHigh
     * setting, the supply as the firmware (GpuRail) and the GpuRailUv
     * setting give it, the chip's OTP offset, and the CRU page kept mapped
     * so a fault can drop the clock from the interrupt. */
    ULONG GpuClkHigh;
    ULONG RailUv;
    ULONG RailSource;           /* 1 firmware, 2 setting, 3 both (the lower) */
    ULONG RailOtpMv, RailOtpMinMhz, RailOtpMaxMhz;
    BOOLEAN RailNotPlain;       /* the firmware read a J, M or S variant */
    BOOLEAN GpuClkHighDefault;  /* GpuClkHigh not set: chosen from the firmware's rail */
    volatile BOOLEAN GpuClkIsHigh;
    PUCHAR CruClkVa;
    volatile ULONG GpuClkFallbacks;
    /* The temperature fallback (adapter.c, ThermDpc; thermal_calc.h): with
     * GpuClkHigh on, the TSADC read once a second; above 85 C the clock is
     * held at 594 MHz until below 75 C for GpuClkRestoreHoldSec.
     * GpuClkWanted is the clock above 600 MHz that was asked for (0 none);
     * a job fault no longer clears it (the fault policy does). The
     * clock writes of GpuClkWrite and the DPC are under ClkLock; the DPC's
     * write itself runs synchronised with the interrupt, where a job fault
     * drops the clock. */
    KSPIN_LOCK ClkLock;
    ULONG GpuClkWanted;
    PUCHAR TsadcVa;             /* mapped only once the CRU says the TSADC runs */
    BOOLEAN TsadcGpuOnly;       /* RK3588: the GPU is channel 5 alone (adapter.c) */
    /* RK3588 above 600 MHz (R88GpuClock, CPLL): the CRU stays mapped so the
     * thermal monitor can drop the clock to GPLL/2 at 85 C. */
    PUCHAR R88Cru;
    ULONG R88HotSel;            /* CLKSEL158 low byte to drop to */
    volatile LONG R88High;      /* 1 while above 600 MHz */
    volatile LONG R88HotDrops;
    ULONG R88Hz, R88HotHz;      /* the rate set at start; after an 85 C drop */
    ULONG R88GpllHz, R88CpllHz; /* as R88GpuClock read them from the CRU */
    MW_DV_SENSOR R88Sensor;     /* the GPU's TSADC reading at run time (ThermMonDpc) */
    volatile LONG R88SensorLost; /* it stopped: the clock went to the lowest step */
    MW_R88DVFS Dvfs;            /* GpuDvfs, the clock at run time (r88dvfs.c) */
    /* RK3588 thermal monitor (ThermMonDpc): no clock to step, only state. */
    volatile BOOLEAN ThermMonOn;
    volatile LONG ThermMonMilliC, ThermMonMaxMilliC;
    volatile LONG ThermMonHot, ThermMonHotEvents, ThermMonInvalid;
    volatile BOOLEAN ThermOn;   /* the timer runs */
    KTIMER ThermTimer;
    KDPC ThermDpc;
    MW_THERMAL Therm;
    volatile ULONG GpuClkThermalDrops, GpuClkThermalRestores;
    /* The clock switch (gpuclk_calc.h): a change asked for is written
     * between two job chains (MwGpuClkBetweenChains, from Kick) or at once
     * when none runs, never under a running chain. ClkPending is the
     * register's low byte | MW_CLK_PENDING, or 0. All at the interrupt's
     * level (synchronised). */
    volatile ULONG ClkPending;
    volatile ULONG ClkSwitches, ClkDeferred;
    /* The fault policy (thermal_calc.h): faults above 600 MHz, counted at
     * the interrupt, folded into Therm by ThermDpc. RestoreHoldMs is the
     * setting GpuClkRestoreHoldSec. The registry trace of drops, restores
     * and the fault lock is written by a work item (ClkLogItem). */
    /* What the job layer saw when dxgkrnl reset the engine or the adapter
     * (a TDR): taken in SyncReset before anything is reset, written to the
     * trace as Tdr<n>_* (n = count mod MW_TDR_SNAPS) by the work item.
     * docs/PERF.md, "TDRs with no job fault". */
    ULONG TdrNode;              /* the node ResetEngine named; 0xFFFFFFFF: ResetFromTimeout */
    MW_TDR_SNAP Tdr[MW_TDR_SNAPS];
    volatile LONG TdrCount;
    LONG TdrLogged;
    ULONG64 LastIsrTick, LastDoneTick, LastChainEndTick, LastPollTick, LastSubmitTick;
    volatile LONG HighFaultEvents;
    LONG HighFaultsSeen;
    ULONG64 RestoreHoldMs;
    PIO_WORKITEM ClkLogItem;
    volatile LONG ClkLogQueued;
    /* dxgkrnl's performance queries, QAI 24 to 27 (adapter.c,
     * perfdata_calc.h): PerfData the setting (default 1, read at start),
     * PerfSeen one bit per type answered once (24 and 25 are journaled and
     * traced only the first time: they come twice a second while Task
     * Manager is open), PerfAnswers how many of each in all. */
    ULONG PerfData;
    volatile LONG PerfSeen;
    volatile ULONG PerfAnswers[4];
    PKTHREAD CopyThread;
    KEVENT CopyEvent;
    FAST_MUTEX CopyLock;
    KSPIN_LOCK LiveLock;        /* LiveAllocs, LiveSerial, and Mdl going to NULL */
    LIST_ENTRY LiveAllocs;
    ULONG64 LiveSerial;
    ULONG PresentGone;          /* presents dropped: an allocation was destroyed first */
    /* The present trace (command.c MwPtSample, published as Pt* by
     * MwPtPublish): what the CPU copies into the firmware framebuffer
     * carried. Written by the copy thread and by SubmitCommand. */
    struct {
        volatile LONG Seq;      /* copies traced */
        ULONG Published;        /* Seq at the last publish */
        ULONG BltFb, BltAlloc, Flip;    /* copies by kind */
        ULONG BlackSrc, LitSrc; /* sampled source all zero, or not */
        ULONG FirstMs, FirstBlackMs, FirstLitMs, LastBlackMs, LastLitMs;   /* since StartMs */
        ULONG StartMs;          /* interrupt time at MwDisplayStart, in ms */
        ULONG LastKind;         /* 1 blt into the framebuffer, 2 blt into an allocation, 3 flip copy */
        ULONG64 LastSrcPa, LastDstPa, LastSrcGpuVa;
        ULONG LastBytes;
        ULONG LastSrcW, LastSrcH, LastSrcPitch, LastSrcFormat, LastSrcFlags;
        ULONG LastNonZero;      /* of PT_SAMPLES source pixels across the middle row */
        ULONG SrcPix, DstBefore, DstAfter;      /* the pixel at the middle of the copy */
        ULONG FenceDone, FenceSubmitted;        /* at the copy */
        ULONG FlushTried, FlushLit;     /* black flip sources: GPU caches cleaned, sampled again */
        ULONG FlushFailed;
        ULONG64 RateTick;       /* MwTick at the last publish, for PtFlipsPerSecX10 */
        ULONG RateFlips;
    } Pt;
    BOOLEAN PresentGpuFlush;    /* setting PresentGpuFlush */
    /* display.c MwVopPeek: the RK3588 VOP2's windows, read only. */
    PUCHAR VopPeekVa;
    ULONG VopPeekLast[8][3], VopPeekMmu[2];
    BOOLEAN VopPeekSeen;
    volatile LONG CopyBusy;
    volatile BOOLEAN CopyStop;
    PHYSICAL_ADDRESS ShownAddr;
    ULONG CopyDeferred;
    ULONG Vsyncs, Flips, FlipCopies, FlipCopySkips;
    /* Why a flip did or did not reach the framebuffer; logged by the stats
     * escape, which runs at passive level. */
    ULONG CommitsPinned, CommitsUnpinned, CommitsNoPath, CommitsNotOurs;
    ULONG PresentFlips;
    ULONG VisibleOn, VisibleOff, FlipsNullAlloc, FlipsInvisible, LastFlipFlags, LastFlipContexts;

    /* Counters for the trace. */
    ULONG Renders, Presents, Submits;
    ULONG PagingOps[16];
    ULONG Maps, MapFails, Unmaps, LastMapPages, Allocations;
    NTSTATUS LastMapStatus;
    ULONG64 LastMapVa, LastAllocVa;
    ULONG Patches, PatchAllocations, PatchPatchLocations, PatchSegment0;
    ULONG PresentBlts, PresentFills, PresentSkips;
    ULONG64 PatchAddress0;

    /* Where the time goes (MW_ESCAPE_STATS_DATA has the meanings): sums in
     * performance-counter ticks, and the moments they are measured from. */
    ULONG64 PerfHz;
    ULONG64 FlipCopyTicks, FlipWaitTicks, JobTicks, PresentBltTicks, VsyncTicks;
    ULONG64 FlipCopyMaxTicks, FlipWaitMaxTicks, JobMaxTicks, VsyncGapMaxTicks;
    ULONG64 JobStartTick, FlipTick, LastVsyncTick;
    ULONG FlipsWhileBusy;

    /* GPU memory, in bytes and by process (memory.c, MW_ESCAPE_MEMORY).
     * Updated with interlocked operations only: zero is the initial
     * state, and nothing has to be set up in AddDevice. */
    volatile LONG64 MemBytes, MemPeakBytes, MemResidentBytes;
    volatile LONG MemCount, MemResidentCount, MemCreates, MemDestroys, MemCreateFails, MemNoSlot;
    MW_MEM_SLOT MemProc[MW_MEM_PROCS];

    /* Preemption (command.c), setting TimeSlice: the least a chain runs, in
     * ms, before a preemption request soft-stops it; 0 is off and the
     * driver behaves as before it existed. Read once, at the first of
     * StartDevice and the DRIVERCAPS query. The rest is at interrupt level. */
    BOOLEAN SliceRead;
    ULONG Slice;
    BOOLEAN PreemptPending;     /* a request waits for the hardware to stop */
    BOOLEAN StopAsked;          /* a soft-stop was written for the running chain */
    BOOLEAN StopSlowSeen;
    BOOLEAN RunningFlag;        /* JOB_CHAIN_FLAG of the running chain */
    MW_CONTEXT *RunningCtx;
    ULONG PreemptFence;
    ULONG ResetGen;
    ULONG64 PreemptTick;        /* performance counter at the request */
    ULONG64 StopAskedAt;        /* interrupt time the soft-stop was written */
    /* Counters (MW_ESCAPE_STATS_DATA has the meanings). */
    ULONG PreemptRequests, PreemptIdle, PreemptOverlap, PreemptDropped;
    /* Setting PreemptAnswer (default 1): with TimeSlice 0, answer node-0
     * preemption requests at the end of the DMA buffers submitted before
     * them; 0 ignores them as before (dxgkrnl then resets node 0). */
    BOOLEAN PreemptAnswer;
    volatile LONG PreemptCalls;         /* node-0 PreemptCommand calls, any setting */
    ULONG PreemptAnswered;              /* node-0 DMA_PREEMPTED sent */
    volatile LONG64 LastPreemptCallTick;
    volatile ULONG LastPreemptCallFence;
    ULONG Node0Notifies;                /* node-0 DMA_COMPLETED sent */
    ULONG SubLogNext;
    MW_SUB_REC SubLog[MW_SUB_LOG];
    ULONG SoftStops, StopsTaken, StopsRacedDone, StopsAtBoundary, StopSlow;
    ULONG Resumes, ResumeMismatch, ResumeLost, StopBadTail, StopUnasked;
    ULONG64 PreemptTicks, PreemptMaxTicks;
    ULONG64 WaitTicks, WaitMaxTicks, WaitOtherMaxTicks;
    ULONG WaitCount, WaitOtherCount;

    /* m5test prof (MW_ESCAPE_PERF_DATA has the meanings). Prof, the
     * Render and map counts are interlocked; everything after them belongs
     * to the queue and changes only at the device's interrupt level. */
    MW_PROF Prof[MW_PERF_DDIS];
    volatile LONG64 RenderAllocs, RenderCmds, MapPages;
    volatile LONG RenderAllocsMax, RenderCmdsMax;
    ULONG PollMs;               /* setting PollMs: the poll timer's period, 1 (default) to 50 */
    ULONG64 SlotJobs[2], SlotTicks[2], SlotMaxTicks[2];
    ULONG SlotHist[2][MW_PERF_BUCKETS];
    ULONG64 FenceCount, FenceTicks, FenceMaxTicks;
    ULONG FenceHist[MW_PERF_BUCKETS];
    ULONG64 GapCount, GapTicks, GapMaxTicks;
    ULONG GapHist[MW_PERF_BUCKETS];
    ULONG64 LastJobEndTick;     /* when the last chain was collected; 0 once the next has started */
    ULONG ReapIsr, ReapPoll, PollRuns;
    volatile LONG64 NotifyTick; /* first DMA_COMPLETED not yet seen by a DPC */
    volatile LONG64 LastDpcTick;    /* the last MwDpcRoutine (DxgkCbNotifyDpc) */
    volatile ULONG LastNotifiedFence, LastNotifiedNode;     /* the last DMA_COMPLETED */
    ULONG64 DpcCount, DpcTicks, DpcMaxTicks;
    ULONG64 QueueDepthSum;
    ULONG QueueDepthMax, Submissions;
    ULONG RingNext;
    MW_PERF_JOB Ring[MW_PERF_RING];

    /* HDMI hot-plug, all of it behind HdmiHpd (hdmi.c, hpd.c). */
    MW_HDMI Hdmi;

    /* HwCursor and VopGamma (vop2x.c). */
    MW_VX Vx;

    /* Zero-copy decode (vdecexport.c): allocations exported to vdpu383.sys.
     * VdecOn while the callback object is registered (UmdVideo and
     * UmdVideoZeroCopy on). VdecLock guards the export list and each
     * allocation's Vdec; VdecRevoke (an event used as a lock) is held while
     * an importer's revoke routine runs and by a release, never together
     * with anything else but VdecLock inside it. */
    BOOLEAN VdecOn;
    FAST_MUTEX VdecLock;
    KEVENT VdecRevoke;
    LIST_ENTRY VdecExports;
    PVOID VdecCallback, VdecRegistration;
    volatile LONG64 VdecSeq;
    ULONG VdecExportsMade, VdecImports, VdecRevokes, VdecRefused;
    /* The last refusal (vdecexport.c VdecNote, MW_VDEC_WHY_*), written to
     * the log key rate-limited; exports that ended before any import. */
    ULONG VdecWhy, VdecWhyStatus, VdecWhyPid, VdecWhyExportPid, VdecWhyPages, VdecWhyExportPages;
    ULONG VdecNotes, VdecEndedUnimported, VdecLastGone;

    /* The decoder's calls through maliwddm (vdecproxy.c, video/vdec_kmd.h):
     * VdecKmdOn from UmdVideo and UmdVideoKmd at the start; the sessions
     * of vdpu383.sys, one per device that asked, under VdecSessGate (an
     * event used as a lock: a session is opened with a Zw call inside). */
    BOOLEAN VdecKmdOn;
    KEVENT VdecSessGate;
    LIST_ENTRY VdecSessions;
    volatile LONG VdecKmdSessions;
    ULONG VdecKmdSessionsMade, VdecKmdCalls, VdecKmdRuns, VdecKmdRefused;
    ULONG VdecKmdLastStatus, VdecKmdLastPid;
};

/* What GPU0's SoC allows (../common/malisoc.h): the RK3576's display
 * hardware, its GPU clock and temperature, its video decoder. The SoC is
 * known from AddDevice on; an adapter without one never exists. */
static __inline BOOLEAN MwSocHas(const MW_ADAPTER *A, ULONG Cap)
{
    return MkSocHas(A->Gpu.Soc, Cap);
}

/* The picture's size in the framebuffer: the firmware's, unless the window
 * is scaling a smaller source mode up (MwScanScale). Any IRQL. */
static __inline UINT MwScrW(const MW_ADAPTER *A)
{
    return A->Scaled ? A->ScrW : A->Fb.Width;
}

static __inline UINT MwScrH(const MW_ADAPTER *A)
{
    return A->Scaled ? A->ScrH : A->Fb.Height;
}

/* The end of a timed DDI call started at T0. Any IRQL. */
static __inline void MwProfEnd(MW_PROF *P, ULONG64 T0)
{
    LONG64 d = (LONG64)(KeQueryPerformanceCounter(NULL).QuadPart - (LONG64)T0), m;

    InterlockedIncrement64(&P->Calls);
    InterlockedAdd64(&P->Ticks, d);
    while (d > (m = P->MaxTicks) && InterlockedCompareExchange64(&P->MaxTicks, d, m) != m)
        ;
}

/* A running maximum shared between threads. */
static __inline void MwMaxLong(volatile LONG *Max, LONG V)
{
    LONG m;
    while (V > (m = *Max) && InterlockedCompareExchange(Max, V, m) != m)
        ;
}

/* The performance counter, at any IRQL. */
static __inline ULONG64 MwTick(void)
{
    return (ULONG64)KeQueryPerformanceCounter(NULL).QuadPart;
}

/* Add the time since Since to a sum and keep the longest. */
static __inline void MwTickAdd(ULONG64 *Sum, ULONG64 *Max, ULONG64 Since)
{
    ULONG64 d = MwTick() - Since;
    *Sum += d;
    if (d > *Max)
        *Max = d;
}

/* ---- trace: Seen_<ddi>, Fail_<ddi> in the device's registry key ---- */
void MwLog(MW_ADAPTER *A, PCWSTR Name, ULONG Value);
void MwLogHook(void *Owner, PCWSTR Name, ULONG Value);
void MwPtPublish(MW_ADAPTER *A);
void MwVopPeek(MW_ADAPTER *A);
void MwVopPeekStart(MW_ADAPTER *A);
void MwPtPublishHook(void *Owner);
NTSTATUS MwCsfProbePrimary(MW_ADAPTER *A, MW_CSF_PROBE_DATA *D);
NTSTATUS MwRet(MW_ADAPTER *A, PCWSTR Name, NTSTATUS St);
void MwEnter(MW_ADAPTER *A, PCWSTR Name);

/* adapter.c: StopDevice's work, from StopDevice and from
 * StopDeviceAndReleasePostDisplayOwnership; once per start. */
void MwAdapterStop(MW_ADAPTER *A);

/* display.c: VidPN and the POST framebuffer */
NTSTATUS MwDisplayStart(MW_ADAPTER *A);
void MwDisplayStop(MW_ADAPTER *A);
DXGKDDI_QUERY_CHILD_RELATIONS MwQueryChildRelations;
DXGKDDI_QUERY_CHILD_STATUS MwQueryChildStatus;
DXGKDDI_QUERY_DEVICE_DESCRIPTOR MwQueryDeviceDescriptor;
DXGKDDI_ISSUPPORTEDVIDPN MwIsSupportedVidPn;
DXGKDDI_RECOMMENDFUNCTIONALVIDPN MwRecommendFunctionalVidPn;
DXGKDDI_ENUMVIDPNCOFUNCMODALITY MwEnumVidPnCofuncModality;
DXGKDDI_SETVIDPNSOURCEVISIBILITY MwSetVidPnSourceVisibility;
DXGKDDI_COMMITVIDPN MwCommitVidPn;
DXGKDDI_UPDATEACTIVEVIDPNPRESENTPATH MwUpdateActiveVidPnPresentPath;
DXGKDDI_RECOMMENDMONITORMODES MwRecommendMonitorModes;
DXGKDDI_QUERYVIDPNHWCAPABILITY MwQueryVidPnHWCapability;
DXGKDDI_SETVIDPNSOURCEADDRESS MwSetVidPnSourceAddress;
DXGKDDI_STOP_DEVICE_AND_RELEASE_POST_DISPLAY_OWNERSHIP MwStopDeviceAndReleasePostDisplayOwnership;
DXGKDDI_SYSTEM_DISPLAY_ENABLE MwSystemDisplayEnable;
DXGKDDI_SYSTEM_DISPLAY_WRITE MwSystemDisplayWrite;

/* backlight.c: a MIPI DSI panel's backlight and the brightness interface */
void MwBacklightStart(MW_ADAPTER *A);
BOOLEAN MwBacklightPresent(MW_ADAPTER *A);
void MwBacklightStop(MW_ADAPTER *A);
void MwBacklightPower(MW_ADAPTER *A, BOOLEAN On);
NTSTATUS MwBacklightQueryInterface(MW_ADAPTER *A, PQUERY_INTERFACE Qi);

/* memory.c: allocations and the aperture segment */
DXGKDDI_CREATEALLOCATION MwCreateAllocation;
DXGKDDI_DESTROYALLOCATION MwDestroyAllocation;
DXGKDDI_DESCRIBEALLOCATION MwDescribeAllocation;
DXGKDDI_GETSTANDARDALLOCATIONDRIVERDATA MwGetStandardAllocationDriverData;
DXGKDDI_OPENALLOCATIONINFO MwOpenAllocation;
DXGKDDI_CLOSEALLOCATION MwCloseAllocation;
DXGKDDI_BUILDPAGINGBUFFER MwBuildPagingBuffer;
NTSTATUS MwQuerySegment(MW_ADAPTER *A, const DXGKARG_QUERYADAPTERINFO *Info);
NTSTATUS MwEscapeAllocInfo(MW_ADAPTER *A, const DXGKARG_ESCAPE *Esc, MW_ESCAPE_ALLOC_INFO_DATA *D);
void MwEscapeMemory(MW_ADAPTER *A, MW_ESCAPE_MEMORY_DATA *D);

/* command.c: devices, contexts, render, submission, fences */
DXGKDDI_CREATEDEVICE MwCreateDevice;
DXGKDDI_DESTROYDEVICE MwDestroyDevice;
DXGKDDI_CREATECONTEXT MwCreateContext;
DXGKDDI_DESTROYCONTEXT MwDestroyContext;
DXGKDDI_RENDER MwRender;
DXGKDDI_RENDERKM MwRenderKm;
DXGKDDI_PRESENT MwPresent;
DXGKDDI_PATCH MwPatch;
DXGKDDI_SUBMITCOMMAND MwSubmitCommand;
DXGKDDI_PREEMPTCOMMAND MwPreemptCommand;
DXGKDDI_QUERYCURRENTFENCE MwQueryCurrentFence;
DXGKDDI_RESETFROMTIMEOUT MwResetFromTimeout;
DXGKDDI_RESTARTFROMTIMEOUT MwRestartFromTimeout;
DXGKDDI_COLLECTDBGINFO MwCollectDbgInfo;
DXGKDDI_GETNODEMETADATA MwGetNodeMetadata;
DXGKDDI_RESETENGINE MwResetEngine;
DXGKDDI_QUERYENGINESTATUS MwQueryEngineStatus;
DXGKDDI_QUERYDEPENDENTENGINEGROUP MwQueryDependentEngineGroup;
DXGKDDI_CANCELCOMMAND MwCancelCommand;
DXGKDDI_CONTROLINTERRUPT MwControlInterrupt;
DXGKDDI_GETSCANLINE MwGetScanLine;
BOOLEAN MwJobInterrupt(MW_ADAPTER *A);    /* from the ISR, at DIRQL */
ULONG MwSetting(MW_ADAPTER *A, PCWSTR Name, ULONG Default);
ULONG MwUmdVideo(MW_ADAPTER *A);     /* adapter.c: UmdVideo, 0 without a decoder */
ULONG MwUmdVideoZeroCopy(MW_ADAPTER *A);  /* adapter.c: UmdVideoZeroCopy, per SoC default */
/* adapter.c: the GPU's temperature (hotter TSADC channel, 0 = no reading)
 * and clock (Hz, 0 = not known) now; pcw.c: the "RK3576 GPU" counters. */
int MwGpuTempMilliC(MW_ADAPTER *A, long *MilliC);
/* r88dvfs.c: the RK3588's GPU clock at run time (GpuDvfs). */
void MwR88DvfsStart(MW_ADAPTER *A);
void MwR88DvfsStop(MW_ADAPTER *A);
void MwR88DvfsTick(void *Owner, ULONG64 BusyTime);
void MwR88DvfsPower(MW_ADAPTER *A, BOOLEAN D0);
void MwR88DvfsStable(MW_ADAPTER *A, BOOLEAN Enabled);
void MwR88DvfsTrace(MW_ADAPTER *A);
NTSTATUS MwR88DvfsQueryInterface(MW_ADAPTER *A, PQUERY_INTERFACE Qi);
ULONG MwR88DvfsTopHz(MW_ADAPTER *A);
ULONG MwGpuClkHzNow(MW_ADAPTER *A);
void MwPcwInit(void);
void MwPcwExit(void);
void MwPcwAttach(MW_ADAPTER *A);
void MwPcwDetach(MW_ADAPTER *A);
void MwGpuClkFallback(MW_ADAPTER *A);
void MwGpuClkBetweenChains(MW_ADAPTER *A);
void MwGpuClkResetFault(MW_ADAPTER *A);
void MwTdrLogQueue(MW_ADAPTER *A);
#define MW_CLK_PENDING 0x80000000u
extern PDRIVER_OBJECT MwDriverObject;
void MwSetSetting(MW_ADAPTER *A, PCWSTR Name, ULONG Value);
/* vdecexport.c */
void MwVdecInit(MW_ADAPTER *A);
void MwVdecStart(MW_ADAPTER *A);
void MwVdecStop(MW_ADAPTER *A);
/* Why the pages go: MW_VDEC_GONE_* (vdecexport.c) */
#define MW_VDEC_GONE_DESTROY    1
#define MW_VDEC_GONE_MAP        2
#define MW_VDEC_GONE_UNMAP      3
void MwVdecGone(MW_ADAPTER *A, MW_ALLOCATION *Alloc, ULONG Why);
NTSTATUS MwEscapeVdecExport(MW_ADAPTER *A, const DXGKARG_ESCAPE *Esc, MW_ESCAPE_VDEC_EXPORT_DATA *D);
/* vdecproxy.c */
void MwVdecKmdInit(MW_ADAPTER *A);
void MwVdecKmdStart(MW_ADAPTER *A);
void MwVdecKmdStop(MW_ADAPTER *A);
void MwVdecKmdDeviceGone(MW_DEVICE *Dev);
NTSTATUS MwEscapeVdecCall(MW_ADAPTER *A, const DXGKARG_ESCAPE *Esc);
void MwScanStart(MW_ADAPTER *A);
void MwScanStop(MW_ADAPTER *A);
void MwScanToFb(MW_ADAPTER *A);
BOOLEAN MwScanScale(MW_ADAPTER *A, UINT Width, UINT Height, UINT How);
void MwScanNativeWindow(MW_ADAPTER *A);
BOOLEAN MwScanUsable(MW_ADAPTER *A, struct _MW_ALLOCATION *P);
#define MW_SCAN_WHY_OFF         1   /* scan-out off, or the IOMMU not translating */
#define MW_SCAN_WHY_NOT_MAPPED  2   /* the primary has no VOP2 address */
#define MW_SCAN_WHY_ROTATED     3   /* the driver has to turn it */
#define MW_SCAN_WHY_SIZE        4   /* HdmiHpd 3: entered, but not the size VP0 shows now */
void MwHpdBlackEvent(MW_ADAPTER *A, LONG Why);
void MwHpdChildPower(MW_ADAPTER *A, ULONG Uid, BOOLEAN On);
/* HdmiDuplicate (hpd.c): the second display's copy of a source-0 flip
 * (command.c, CopyLock held), and a rotation changed without a commit
 * (display.c). */
void MwHpdCloneCopy(MW_ADAPTER *A, struct _MW_ALLOCATION *P, const UCHAR *Src);
void MwHpdCloneRotated(MW_ADAPTER *A);
BOOLEAN MwHpdFbEnter(MW_ADAPTER *A);
void MwHpdFbLeave(MW_ADAPTER *A);
ULONG MwScanWhy(MW_ADAPTER *A, struct _MW_ALLOCATION *P);
void MwScanCheck(MW_ADAPTER *A);
void MwScanPower(MW_ADAPTER *A, BOOLEAN On);
ULONG MwScanMmuStatus(MW_ADAPTER *A, ULONG Which, ULONG *FaultAddr);
ULONG MwScanDiag(MW_ADAPTER *A, ULONG Iova, ULONG *Dte0, ULONG *Dte1);
BOOLEAN MwScanFlip(MW_ADAPTER *A, struct _MW_ALLOCATION *P);
/* scanout.c, HdmiExtend's source 1 */
ULONG MwScan2Why(MW_ADAPTER *A, struct _MW_ALLOCATION *P);
BOOLEAN MwScan2Flip(MW_ADAPTER *A, struct _MW_ALLOCATION *P);
void MwScan2ToFb(MW_ADAPTER *A);
/* The same for a given extra source (S2 or S3); MwScan2ToFb does both. */
ULONG MwScanXWhy(MW_ADAPTER *A, const MW_SRC2 *S, struct _MW_ALLOCATION *P);
BOOLEAN MwScanXFlip(MW_ADAPTER *A, MW_SRC2 *S, struct _MW_ALLOCATION *P);
void MwScanXToFb(MW_ADAPTER *A, MW_SRC2 *S);
void MwScanWinToFb(MW_ADAPTER *A, ULONG Mst, ULONG Cfg, ULONG Pa);
UINT MwFlipDegrees(MW_ADAPTER *A, struct _MW_ALLOCATION *P);
void MwScanMap(MW_ADAPTER *A, struct _MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages);
void MwScanUnmap(MW_ADAPTER *A, struct _MW_ALLOCATION *P);
NTSTATUS MwScanSet(MW_ADAPTER *A, MW_ESCAPE_SCANOUT_DATA *D);
void MwCommandInit(MW_ADAPTER *A);
/* The CSF backend's hooks into the command path (command.c). */
void MwCsfHooks(MW_ADAPTER *A, MW_CSF_HOOKS *H);
void MwCopyForget(MW_ADAPTER *A, struct _MW_ALLOCATION *Alloc, BOOLEAN Freed);
void MwAllocLive(MW_ADAPTER *A, struct _MW_ALLOCATION *Alloc);
void MwAllocDead(MW_ADAPTER *A, struct _MW_ALLOCATION *Alloc);
void MwAllocNoPages(MW_ADAPTER *A, struct _MW_ALLOCATION *Alloc);
PUCHAR MwAllocKva(struct _MW_ALLOCATION *Alloc, PMDL Mdl);
void MwAllocKvaRelease(struct _MW_ALLOCATION *Alloc);
void MwDcClean(PVOID Va, SIZE_T Length);            /* cache.asm */
void MwDcCleanInvalidate(PVOID Va, SIZE_T Length);
void MwCommandStop(MW_ADAPTER *A);
void MwCommandFree(MW_ADAPTER *A);     /* RemoveDevice: the vsync timer */
void MwArmPoll(MW_ADAPTER *A);
void MwCommandSettings(MW_ADAPTER *A);
NTSTATUS MwPerfSnapshot(MW_ADAPTER *A, MW_ESCAPE_PERF_DATA *D);   /* PASSIVE; the queue's part */

/* hdmi.c: the RK3576 HDMI hardware, ported from edk2-rk3576 */
NTSTATUS MwHdmiMap(MW_ADAPTER *A);
void MwHdmiUnmap(MW_ADAPTER *A);
BOOLEAN MwHdmiPowered(MW_ADAPTER *A);
BOOLEAN MwHdmiReadHpd(MW_ADAPTER *A, ULONG *Raw);
NTSTATUS MwHdmiReadEdid(MW_ADAPTER *A, UCHAR *Buf, ULONG Max, ULONG *Len);
ULONG MwHdmiScrambleCheck(MW_ADAPTER *A);  /* hdmi.c: 0 fine, 1 lost, 2 lost and written again */
NTSTATUS MwHdmiModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch);
NTSTATUS MwHdmiDsiRestore(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch);
NTSTATUS MwHdmiPanelToVp2(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch, BOOLEAN FromVp0);
void MwHdmiVp2Park(MW_ADAPTER *A);
/* dp.c (UsbcDp) */
BOOLEAN MwDpStart(MW_ADAPTER *A);
BOOLEAN MwDpReadEdid(MW_ADAPTER *A);
BOOLEAN MwDpSinkThere(MW_ADAPTER *A);
NTSTATUS MwDpModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch);
void MwDpPark(MW_ADAPTER *A);
void MwDpUnmap(MW_ADAPTER *A);
void MwDpReadback(MW_ADAPTER *A, PCWSTR Prefix);
void MwDpReadbackLog(MW_ADAPTER *A);
void MwDpAuxRecover(MW_ADAPTER *A);
NTSTATUS MwDpRetrain(MW_ADAPTER *A);
ULONG MwDpPowerBits(MW_ADAPTER *A);
ULONG MwDpGoneState(MW_ADAPTER *A, ULONG *Hpd);
BOOLEAN MwDpRefreshCaps(MW_ADAPTER *A);

/* usbcport.c (UsbcDp 2: DP hot-plug with rkusbcpd) */
#define MW_USBC_NONE    0u
#define MW_USBC_GONE    1u      /* the alt mode is gone: disconnect now */
void MwUsbcPortOpen(MW_ADAPTER *A);
void MwUsbcPortClose(MW_ADAPTER *A);
ULONG MwUsbcPortPoll(MW_ADAPTER *A);
ULONG MwHdmiVpRawStatus(MW_ADAPTER *A);

/* rk356x.c: the RK3566/RK3568 display hardware (hdmi.c's functions when
 * A->Hdmi.R68). MwR68Settings decides R68 (from MwHpdSettings). */
BOOLEAN MwR68Settings(MW_ADAPTER *A);
/* vop2x.c: the VOP2 cursor and gamma LUT */
void MwVxStart(MW_ADAPTER *A);
void MwVxStop(MW_ADAPTER *A);
void MwVxFree(MW_ADAPTER *A);
void MwVxDriverCaps(MW_ADAPTER *A, DXGK_DRIVERCAPS *Caps);
NTSTATUS MwVxSetPointerShape(MW_ADAPTER *A, const DXGKARG_SETPOINTERSHAPE *Arg);
NTSTATUS MwVxSetPointerPosition(MW_ADAPTER *A, const DXGKARG_SETPOINTERPOSITION *Arg);
void MwVxGammaPath(MW_ADAPTER *A, const D3DKMDT_VIDPN_PRESENT_PATH *P);
void MwVxVpOn(MW_ADAPTER *A, ULONG Vp, ULONG DspCtrl);
void MwVxCommitted(MW_ADAPTER *A);
void MwVxRetry(MW_ADAPTER *A);
/* RK3588 (hdmi.c): MwR88Settings decides A->Hdmi.R88 from MwHpdSettings
 * (HdmiHpd 1 or more only); MwR88PortWanted and MwR88UsePort let the
 * poll thread move to the other HDMI port while nothing is connected;
 * MwR88PanelTiming is the panel's timing as VP2 ran it at start. */
BOOLEAN MwR88Settings(MW_ADAPTER *A, ULONG Level);
ULONG MwR88PortWanted(MW_ADAPTER *A);
void MwR88UsePort(MW_ADAPTER *A, ULONG Port);
BOOLEAN MwR88PanelTiming(MW_ADAPTER *A, MW_TIMING *T);
/* HdmiExtend on the RK3588 (hdmi.c): the panel's window on VP2 on or
 * off, and a target's window (MwR88DualWin). */
void MwR88PanelWindow(MW_ADAPTER *A, BOOLEAN On);
int MwR88Win(MW_ADAPTER *A, ULONG Target, MW_DUAL_WIN *W);
void MwR88CloneWin(MW_ADAPTER *A, ULONG Tgt, const MW_R88_SCL *S, UINT W, UINT H, ULONG Fb, ULONG Pitch);
void MwR88Readback(MW_ADAPTER *A, PCWSTR Prefix);
NTSTATUS MwR68Map(MW_ADAPTER *A);
void MwR68Unmap(MW_ADAPTER *A);
BOOLEAN MwR68Powered(MW_ADAPTER *A);
BOOLEAN MwR68ReadHpd(MW_ADAPTER *A, ULONG *Raw);
NTSTATUS MwR68ReadEdid(MW_ADAPTER *A, UCHAR *Buf, ULONG Max, ULONG *Len);
NTSTATUS MwR68ModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch);
NTSTATUS MwR68DsiRestore(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch);
NTSTATUS MwR68PanelToVp2(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch, BOOLEAN FromVp0);
void MwR68PanelWindow(MW_ADAPTER *A, BOOLEAN On);
ULONG MwR68VpRawStatus(MW_ADAPTER *A);
int MwR68Win(MW_ADAPTER *A, ULONG Target, MW_DUAL_WIN *W);
BOOLEAN MwR68PanelTiming(MW_ADAPTER *A, MW_TIMING *T);
void MwR68Readback(MW_ADAPTER *A, PCWSTR Prefix);

/* hpd.c: hot-plug as Windows sees it */
void MwHpdSettings(MW_ADAPTER *A);
NTSTATUS MwHpdReserve(MW_ADAPTER *A);
void MwHpdStart(MW_ADAPTER *A);
void MwHpdStop(MW_ADAPTER *A);
void MwHpdDisplayStop(MW_ADAPTER *A);
NTSTATUS MwHpdQueryChildRelations(MW_ADAPTER *A, PDXGK_CHILD_DESCRIPTOR C, ULONG Size);
NTSTATUS MwHpdQueryChildStatus(MW_ADAPTER *A, PDXGK_CHILD_STATUS S);
NTSTATUS MwHpdQueryDeviceDescriptor(MW_ADAPTER *A, ULONG ChildUid, PDXGK_DEVICE_DESCRIPTOR D);
NTSTATUS MwHpdIsSupportedVidPn(MW_ADAPTER *A, DXGKARG_ISSUPPORTEDVIDPN *Arg);
NTSTATUS MwHpdEnumVidPnCofuncModality(MW_ADAPTER *A, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Arg);
NTSTATUS MwHpdCommitVidPn(MW_ADAPTER *A, const DXGKARG_COMMITVIDPN *Arg);
NTSTATUS MwHpdRecommendMonitorModes(MW_ADAPTER *A, const DXGKARG_RECOMMENDMONITORMODES *Arg);
/* hpd.c, HdmiExtend's source 1 (display.c, command.c, memory.c) */
NTSTATUS MwDualSetAddress(MW_ADAPTER *A, const DXGKARG_SETVIDPNSOURCEADDRESS *Arg);
NTSTATUS MwDualVisibility(MW_ADAPTER *A, ULONG Src, BOOLEAN Visible);
MW_SRC2 *MwDualSrc(MW_ADAPTER *A, ULONG Src);
ULONG MwDualSourceOfAlloc(MW_ADAPTER *A, const struct _MW_ALLOCATION *P);
void MwDualCopy(MW_ADAPTER *A);
static __inline BOOLEAN MwDualOn(const MW_ADAPTER *A)
{
    return A->Hdmi.Extend;
}
/* An extra source's id is one this adapter reported (1, or 2 with Sources3). */
static __inline BOOLEAN MwDualSrcOk(const MW_ADAPTER *A, ULONG Src)
{
    return A->Hdmi.Extend && (Src == 1 || (Src == 2 && A->Hdmi.Sources3));
}
/* display.c's, for hpd.c */
UINT MwPathDegrees(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION R);
void MwSetRotation(MW_ADAPTER *A, UINT Deg, PCWSTR Why);

/* The driver's source for a VidPN source (and back: it is a swap). Only
 * the RK3588 with the panel ever swaps (Hdmi.SrcSwap, hpd.c DualCommit). */
static __inline ULONG MwSrcIn(const MW_ADAPTER *A, ULONG Src)
{
    return MwDualSwapSrc(A->Hdmi.SrcSwap, Src);
}
