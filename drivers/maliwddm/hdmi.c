// SPDX-License-Identifier: GPL-2.0
/*
 * The RK3576's HDMI output, driven from Windows: hot-plug detect, DDC (the
 * EDID and SCDC), the HDPTX PHY, the DW-HDMI-QP controller, VOP2 video
 * port 0, and the HDMI audio preset. Only ever reached with the HdmiHpd
 * setting on (hpd.c says what runs at which level).
 *
 * Ported from the firmware that lights this board, not invented: every
 * sequence below is edk2-rk3576's (main, ae2f55e), with its order, its
 * values and its delays:
 *
 *   HPD          DwHdmiQpLib.c DwHdmiReadHpd, DwHdmiQpConnectorPreInit
 *   DDC          DwHdmiQpLib.c DwHdmiI2cInit, DwHdmiI2cRead/Write,
 *                DwHdmiQpI2cXfer, DwHdmiReadEdidBlock, DwHdmiScdcRead/Write
 *   clocks       LCKFB/TaishanPi3M RockchipPlatformLib.c HdmiTxIomux
 *   controller   DwHdmiQpLib.c DwHdmiQpSetup, steps [0] to [11]
 *   PHY          PhyRockchipSamsungHdptxHdmi.c HdptxRopllCmnConfig,
 *                HdptxPrePowerUp, HdptxPostEnablePll,
 *                HdptxRopllTmdsModeConfig, HdptxPostEnableLane
 *   VOP2 VP0     Vop2Dxe.c Vop2Init, Vop2IfConfig, Vop2PostConfig,
 *                Vop2SetSmartWin, Vop2Enable, Vop2DsiHandoffOsHandler
 *   audio        DwHdmiQpAudio.c
 *
 * Where the firmware and mainline Linux disagree the firmware wins, since it
 * is what has put a picture on this board; the places are noted where they
 * are written. In short: no PRE_DITHER_DOWN_EN on RGB888 (mainline sets
 * it; memory project_rk3576_dspctrl_predither), DCLK_VP0 switched to the
 * PHY's pixel clock with VP0 in standby around the switch (mainline does it
 * from atomic_enable before standby is released), VIDEO_INTERFACE_CONFIG0
 * left 0, SCDC RR_Enable cleared (vendor), DDC SCL counts 0x085c085c
 * (mainline's, memory project_rk3576_ddc_timing), and no AMD packet with
 * audio.
 *
 * Board-specific steps of the firmware's HdmiTxIomux are not repeated: the
 * TaishanPi 3M's level-shifter enable (GPIO4 PC6) and the pin mux are left
 * as the firmware set them in DwHdmiQpConnectorPreInit, which runs on
 * every boot whichever screen it picks.
 *
 * Registers are mapped by physical address, as scanout.c maps the VOP2's:
 * GPU0's _CRS has the GPU and, for a panel, the backlight, and a resource
 * added there would move the backlight's index (backlight.c). See
 * docs/HDMI-HPD.md for the ACPI alternative.
 *
 * Writes to the VOP2 follow scanout.c's rule: the window and port registers
 * are written, never read back. Two VOP2 reads remain, both of status the
 * firmware itself polls: VP0's interrupt raw status for DSP_HOLD_VALID
 * (Vop2DsiHandoffOsHandler) and nothing else.
 *
 * The RK3588 (A->Hdmi.R88, rk3588_hdmi_calc.h) has the same controller and
 * PHY twice, HDMI0 and HDMI1. The DDC, PHY and controller code below serves
 * both SoCs; H->Ctl, H->Phy and H->PhyGrf are the port in use. What the
 * RK3588 does differently is in "the RK3588" near the end of this file and
 * in the few places marked R88: the port is VP2, where edk2-rk3588 always
 * drives its one output, through the firmware's own window; the output is
 * chosen in DSP_IF_EN; DCLK_VOP2 is switched to the PHY's pixel clock in
 * CLKSEL_CON(112); HPD is in SYS_GRF SOC_STATUS1; the PHY resets are split
 * between the CRU and the PMU1CRU; the PHY PLL is waited for as mainline
 * and edk2-rk3588 do (CLK_RDY only); the controller is written only once
 * the PHY PLL runs (edk2-rk3588 DwHdmiQpSetup: "Must enable PHY PLL before
 * accessing any HDMI config registers"); the DDC timer base and SCL counts
 * are left as the firmware left them (edk2-rk3588 never writes them); and
 * mclk for audio is the firmware's. At start the RK3588 path reads what
 * the firmware left on VP2 (MwR88Settings) and puts it back for the panel.
 */
#include "maliwddm.h"

/* ---- where things are (edk2-rk3576 DwHdmiQpLib.h, Vop2Regs.h, Soc.h) ---- */

#define PA_IOC          0x2604A000u     /* SYS GRF 0x26040000 + 0xA000: IOMUX, pulls, HPD */
#define PA_GPIO4        0x2AE40000u
#define PA_VO0_GRF      0x2601A000u
#define PA_HDPTX_GRF    0x26032000u
#define PA_HDPTX_PHY    0x2B000000u
#define PA_HDMI         0x27DA0000u
#define PA_CRU          0x27200000u
#define PA_PMU1CRU      0x27220000u
#define PA_PMU          0x27380000u
#define PA_VOP          0x27D00000u

#define SZ_PHY          0x2000u
#define SZ_HDMI         0x4000u
#define SZ_VOP          0x2000u

enum { M_IOC = 1, M_GPIO4 = 2, M_VO0 = 4, M_PHYGRF = 8, M_PHY = 16, M_CTL = 32, M_CRU = 64,
       M_PMU1CRU = 128, M_PMU = 256, M_VOP = 512, M_ALL = 1023 };

/* IOC (offsets within PA_IOC) */
#define IOC_MISC_CON0           0x400
#define IOC_HDMI_HPD_STATUS     0x440
#define HPD_LEVEL_INT           (1u << 3)
#define HPD_PORT_LEVEL          (1u << 6)
#define GPIO_EXT_PORT           0x70
#define GPIO4_PC1               (1u << 17)

/* PMU: power domain status (Vop2Rk3576.c, mainline pm-domains.c) */
#define PMU_REPAIR_STATUS       0x570
#define PD_VOP                  (1u << 11)
#define PD_VO0                  (1u << 15)

/* VO0 GRF */
#define VO0_GRF_SOC_CON1        0x04
#define VO0_GRF_SOC_CON8        0x20

/* HDPTX GRF */
#define GRF_HDPTX_CON0          0x00
#define LC_REF_CLK_SEL          (1u << 11)
#define HDPTX_I_PLL_EN          (1u << 7)
#define HDPTX_I_BIAS_EN         (1u << 6)
#define HDPTX_I_BGR_EN          (1u << 5)
#define HDPTX_MODE_SEL          (1u << 0)
#define GRF_HDPTX_STATUS        0x80
#define HDPTX_O_PLL_LOCK_DONE   (1u << 3)
#define HDPTX_O_PHY_CLK_RDY     (1u << 2)
#define HDPTX_O_PHY_RDY         (1u << 1)

/* PMU1CRU */
#define PMU1CRU_SOFTRST_CON00   0xA00
#define PMU1CRU_SOFTRST_CON01   0xA04
#define HDPTX_APB_RST           (1u << 1)
#define HDPTX_INIT_RST          (1u << 9)
#define HDPTX_CMN_RST           (1u << 10)
#define HDPTX_LANE_RST          (1u << 11)
#define HDPTX_ALL_RST           (HDPTX_INIT_RST | HDPTX_CMN_RST | HDPTX_LANE_RST)

/* CRU */
#define CRU_CLKSEL(n)           (0x300u + (n) * 4u)
#define CRU_GATE(n)             (0x800u + (n) * 4u)
#define CRU_SOFTRST(n)          (0xA00u + (n) * 4u)
#define CRU_GPLL_CON0           0x1C0
#define CRU_CPLL_CON0           0x1A0
#define CRU_MODE_CON00          0x280

/* HDPTX PHY: register n is at n * 4 */
#define PHYR(n)                 ((ULONG)(n) * 4u)

/* DW-HDMI-QP */
#define GLOBAL_SWRESET_REQUEST  0x40
#define AUDIO_SWINIT_P          (1u << 10)
#define GLOBAL_SWDISABLE        0x44
#define AUDIO_SWDISABLE         (1u << 10)
#define VIDEO_SWDISABLE         (1u << 6)
#define TIMER_BASE_CONFIG0      0x80
#define I2CM_SM_SCL_CONFIG0     0xe0
#define I2CM_FM_SCL_CONFIG0     0xe4
#define I2CM_CONTROL0           0xec
#define I2CM_INTERFACE_CONTROL0 0xf4
#define I2CM_ADDR               0xff000
#define I2CM_SLVADDR            0xfe0
#define I2CM_WR_MASK            0x1e
#define I2CM_EXT_READ           (1u << 4)
#define I2CM_FM_READ            (1u << 2)
#define I2CM_FM_WRITE           (1u << 1)
#define I2CM_FM_EN              (1u << 0)
#define I2CM_INTERFACE_CONTROL1 0xf8
#define I2CM_SEG_PTR            0x7f80
#define I2CM_SEG_ADDR           0x7f
#define I2CM_WRDATA_0_3         0xfc
#define I2CM_RDDATA_0_3         0x10c
#define FLT_CONFIG0             0x160
#define AUDIO_INTERFACE_CONFIG0 0x820
#define AUDIO_INTERFACE_CONTROL0 0x82c
#define FRAME_COMPOSER_CONFIG9  0x864
#define KEEPOUT_REKEY_CFG       (3u << 8)
#define KEEPOUT_REKEY_ALWAYS    (2u << 8)
#define HDCP2LOGIC_CONFIG0      0x8e0
#define HDCP2_BYPASS            (1u << 0)
#define SCRAMB_CONFIG0          0x960
#define SCRAMB_EN               (1u << 0)
#define LINK_CONFIG0            0x968
#define OPMODE_FRL_4LANES       (1u << 8)
#define OPMODE_DVI              (1u << 4)
#define OPMODE_FRL              (1u << 0)
#define PKTSCHED_PKT_CONFIG1    0xa9c
#define PKTSCHED_VSI_FIELDRATE  (1u << 14)
#define PKTSCHED_AVI_FIELDRATE  (1u << 12)
#define PKTSCHED_PKT_EN         0xaa8
#define PKTSCHED_AUDI_TX_EN     (1u << 15)
#define PKTSCHED_AVI_TX_EN      (1u << 13)
#define PKTSCHED_VSI_TX_EN      (1u << 12)
#define PKTSCHED_AMD_TX_EN      (1u << 8)
#define PKTSCHED_GCP_TX_EN      (1u << 3)
#define PKTSCHED_AUDS_TX_EN     (1u << 2)
#define PKTSCHED_ACR_TX_EN      (1u << 1)
#define PKTSCHED_PKT_CONTROL0   0xaac
#define PKT_VSI_CONTENTS0       0xbc0
#define PKT_VSI_CONTENTS7       0xbdc
#define PKT_AVI_CONTENTS0       0xbe0
#define PKT_AUDI_CONTENTS0      0xc20
#define AUDPKT_CONTROL0         0xe20
#define AUDPKT_ACR_CONTROL0     0xe40
#define AUDPKT_ACR_CONTROL1     0xe44
#define AUDPKT_CHSTATUS_OVR0    0xe60
#define AUDPKT_CHSTATUS_OVR1    0xe64
#define MAINUNIT_0_INT_MASK_N   0x3014
#define MAINUNIT_1_INT_STATUS   0x3020
#define MAINUNIT_1_INT_MASK_N   0x3024
#define MAINUNIT_1_INT_CLEAR    0x3028
#define I2CM_NACK_RCVD          (1u << 2)
#define I2CM_READ_REQUEST       (1u << 1)
#define I2CM_OP_DONE            (1u << 0)

/* VOP2 (RK3576) */
#define VOP_CFG_DONE            0x000
#define VOP_CFG_DONE_VP0        0x00018001u
#define VOP_LINE_FLAG0          0x070
#define VOP_VP0_INT_CLR         0x0A4
#define VOP_VP0_INT_RAW         0x0AC
#define VP_INT_DSP_HOLD_VALID   (1u << 6)
#define VP_INT_POST_BUF_EMPTY   (1u << 4)       /* rockchip_drm_vop2.h VP_INT_POST_BUF_EMPTY */
#define VP0_COLOR_BAR_CTRL      0xC08
/* The value Vop2Init leaves on VP0: POST_URGENCY_EN (bit 8), THL 4 (19:16),
 * THH 6 (23:20). Bit 0 turns the VP's own colour bars on (HdmiDiag 1). */
#define VP0_COLOR_BAR_FW        0x00640100u
#define VOP_MIPI0_IF_CTRL       0x180
#define VOP_HDMI0_IF_CTRL       0x184
#define VP0_DSP_CTRL            0xC00
#define VP0_CLK_CTRL            0xC0C
#define VP0_PRE_SCAN_HTIMING    0xC30
#define VP0_POST_DSP_HACT_INFO  0xC34
#define VP0_POST_DSP_VACT_INFO  0xC38
#define VP0_POST_SCL_FACTOR     0xC3C
#define VP0_POST_SCL_CTRL       0xC40
#define VP0_DSP_HTOTAL_HS_END   0xC48
#define VP0_DSP_HACT_ST_END     0xC4C
#define VP0_DSP_VTOTAL_VS_END   0xC50
#define VP0_DSP_VACT_ST_END     0xC54
#define ESMART0_YRGB_MST        0x1814
#define ESMART0_VIR             0x181C
#define ESMART0_ACT_INFO        0x1820
#define ESMART0_DSP_INFO        0x1824
#define ESMART0_DSP_ST          0x1828

/* ---- access ---- */

static __inline void Wr(PUCHAR B, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(B + Off), V);
}

static __inline ULONG Rd(PUCHAR B, ULONG Off)
{
    return READ_REGISTER_ULONG((PULONG)(B + Off));
}

/* A hiword-masked write: the upper half says which bits of the lower may change. */
static __inline void Hw(PUCHAR B, ULONG Off, ULONG Mask, ULONG Val)
{
    Wr(B, Off, (Mask << 16) | (Val & Mask));
}

static __inline void Mod(PUCHAR B, ULONG Off, ULONG Val, ULONG Mask)
{
    Wr(B, Off, (Rd(B, Off) & ~Mask) | Val);
}

static void Us(ULONG Us_)
{
    KeStallExecutionProcessor(Us_);
}

/* PASSIVE_LEVEL: a wait of a few ms or more, which may run long. */
static void Ms(ULONG Ms_)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)Ms_ * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static PUCHAR MapOne(ULONG Pa, SIZE_T Len)
{
    PHYSICAL_ADDRESS p;
    p.QuadPart = Pa;
    return (PUCHAR)MmMapIoSpaceEx(p, Len, PAGE_READWRITE | PAGE_NOCACHE);
}

typedef struct _REGION {
    SIZE_T Field;               /* offset of the PUCHAR in MW_HDMI */
    ULONG Pa;
    SIZE_T Len;
    ULONG Bit;
} REGION;

static const REGION Regions[] = {
    { FIELD_OFFSET(MW_HDMI, Ioc), PA_IOC, PAGE_SIZE, M_IOC },
    { FIELD_OFFSET(MW_HDMI, Gpio4), PA_GPIO4, PAGE_SIZE, M_GPIO4 },
    { FIELD_OFFSET(MW_HDMI, Vo0Grf), PA_VO0_GRF, PAGE_SIZE, M_VO0 },
    { FIELD_OFFSET(MW_HDMI, PhyGrf), PA_HDPTX_GRF, PAGE_SIZE, M_PHYGRF },
    { FIELD_OFFSET(MW_HDMI, Phy), PA_HDPTX_PHY, SZ_PHY, M_PHY },
    { FIELD_OFFSET(MW_HDMI, Ctl), PA_HDMI, SZ_HDMI, M_CTL },
    { FIELD_OFFSET(MW_HDMI, Cru), PA_CRU, PAGE_SIZE, M_CRU },
    { FIELD_OFFSET(MW_HDMI, Pmu1Cru), PA_PMU1CRU, PAGE_SIZE, M_PMU1CRU },
    { FIELD_OFFSET(MW_HDMI, Pmu), PA_PMU, PAGE_SIZE, M_PMU },
    { FIELD_OFFSET(MW_HDMI, Vop), PA_VOP, SZ_VOP, M_VOP },
};

static PUCHAR *RegionVa(MW_HDMI *H, ULONG I)
{
    return (PUCHAR *)((PUCHAR)H + Regions[I].Field);
}

static NTSTATUS R88Map(MW_ADAPTER *A);
static void R88Unmap(MW_ADAPTER *A);
static BOOLEAN R88Powered(MW_ADAPTER *A);
static BOOLEAN R88Clocked(MW_HDMI *H, ULONG *Raw);
static BOOLEAN R88ReadHpd(MW_ADAPTER *A, ULONG *Raw);
static NTSTATUS R88ModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch);
static NTSTATUS R88DsiRestore(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch);
static void HdmiClocks(MW_HDMI *H);

NTSTATUS MwHdmiMap(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    if (A->Hdmi.R68)
        return MwR68Map(A);
    if (A->Hdmi.R88)
        return R88Map(A);

    for (ULONG i = 0; i < ARRAYSIZE(Regions); i++) {
        PUCHAR *va = RegionVa(H, i);
        if (*va == NULL)
            *va = MapOne(Regions[i].Pa, Regions[i].Len);
        if (*va != NULL)
            H->Mapped |= Regions[i].Bit;
    }
    MwLog(A, L"Hpd_Mapped", H->Mapped);
    return H->Mapped == M_ALL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

void MwHdmiUnmap(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    if (A->Hdmi.R68) {
        MwR68Unmap(A);
        return;
    }
    if (A->Hdmi.R88) {
        R88Unmap(A);
        return;
    }

    for (ULONG i = 0; i < ARRAYSIZE(Regions); i++) {
        PUCHAR *va = RegionVa(H, i);
        if (*va != NULL) {
            MmUnmapIoSpace(*va, Regions[i].Len);
            *va = NULL;
        }
    }
    H->Mapped = 0;
}

/* PD_VOP and PD_VO0 up (the firmware's Rk3576DisplayPowerDomainsOn): the
 * controller, the PHY GRF and the VOP2 answer only then, and an access to
 * a domain that is off is a synchronous external abort. */
BOOLEAN MwHdmiPowered(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG v;
    if (A->Hdmi.R68)
        return MwR68Powered(A);
    if (A->Hdmi.R88)
        return R88Powered(A);

    if (H->Mapped != M_ALL)
        return FALSE;
    v = Rd(H->Pmu, PMU_REPAIR_STATUS);
    return (v & (PD_VOP | PD_VO0)) == (PD_VOP | PD_VO0);
}

/* The controller's and the PHY's bus clocks ungated (what HdmiTxIomux
 * ungates: CRU GATE_CON63 bits 0, 1, 3, 12-14 and GATE_CON64 bits 7-9,
 * PMU1CRU GATE_CON0 bit 1). DDC is only tried then: a register access to a
 * block whose clock is gated would be a bus error. A mode set ungates them
 * itself (HdmiClocks). Raw: the three gate words packed for the trace. */
static BOOLEAN Clocked(MW_HDMI *H, ULONG *Raw)
{
    ULONG g63, g64, p0;

    if (H->R88)
        return R88Clocked(H, Raw);
    g63 = Rd(H->Cru, 0x800 + 63 * 4);
    g64 = Rd(H->Cru, 0x800 + 64 * 4);
    p0 = Rd(H->Pmu1Cru, 0x800);

    *Raw = (g63 & 0x700B) | (g64 & 0x0380) << 16 | (p0 & 0x2) << 30;
    return (g63 & 0x700B) == 0 && (g64 & 0x0380) == 0 && (p0 & 0x2) == 0;
}

/* ---- hot-plug detect ----
 *
 * IOC_HDMI_HPD_STATUS, as DwHdmiReadHpd reads it. Bit 3 (LEVEL_INT) is what
 * mainline's dw_hdmi_qp_rk3576_read_hpd tests and what the firmware's HPD
 * wait in ConnectorPreInit polls; it follows the pad only because the
 * firmware leaves HPD_INT_CLR set in IOC_MISC_CON0 (SetIomux). Bit 6 is the
 * vendor's HDMITX_HPD_PORT_LEVEL. HdmiHpdSource picks which; the raw word
 * goes to the trace with the GPIO4_PC1 pad level in bit 8. */
BOOLEAN MwHdmiReadHpd(MW_ADAPTER *A, ULONG *Raw)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG st, pad;
    if (A->Hdmi.R68)
        return MwR68ReadHpd(A, Raw);
    if (A->Hdmi.R88)
        return R88ReadHpd(A, Raw);

    if ((H->Mapped & (M_IOC | M_GPIO4)) != (M_IOC | M_GPIO4)) {
        *Raw = 0xFFFFFFFFu;
        return FALSE;
    }
    st = Rd(H->Ioc, IOC_HDMI_HPD_STATUS);
    pad = (Rd(H->Gpio4, GPIO_EXT_PORT) & GPIO4_PC1) ? 1u : 0u;
    *Raw = (st & 0xFF) | pad << 8 | (Rd(H->Ioc, IOC_MISC_CON0) & 0xFF) << 16;
    switch (H->Source) {
    case 1:  return (st & HPD_PORT_LEVEL) != 0;
    case 2:  return pad != 0;
    default: return (st & HPD_LEVEL_INT) != 0;
    }
}

/* ---- DDC: the controller's I2C master ---- */

typedef struct _DDC {
    MW_ADAPTER *A;
    PUCHAR C;
    ULONG SlaveReg;
    BOOLEAN IsRegAddr, IsSegment;
    ULONG64 Deadline;           /* interrupt time, 100 ns */
    ULONG Timeouts, Nacks;
} DDC;

static ULONG64 Now100ns(void)
{
    return KeQueryInterruptTime();
}

/* DwHdmiI2cInit. R88: the timer base and SCL counts as the firmware left
 * them (edk2-rk3588's DwHdmiI2cInit does not write them). */
static void DdcInit(PUCHAR C, BOOLEAN R88)
{
    Wr(C, MAINUNIT_0_INT_MASK_N, 0);
    Wr(C, MAINUNIT_1_INT_MASK_N, 0);
    if (!R88)
        Wr(C, TIMER_BASE_CONFIG0, 0x179A7B00);     /* 396 MHz */
    Wr(C, I2CM_CONTROL0, 0x01);                 /* software reset */
    if (!R88) {
        Wr(C, I2CM_SM_SCL_CONFIG0, 0x085c085c);
        Wr(C, I2CM_FM_SCL_CONFIG0, 0x085c085c);
    }
    Mod(C, I2CM_INTERFACE_CONTROL0, 0, I2CM_FM_EN);
    Wr(C, MAINUNIT_1_INT_CLEAR, I2CM_OP_DONE | I2CM_NACK_RCVD);
}

/* One operation: started, then up to 20 ms for DONE or NACK, polled every
 * 20 us where the firmware waits 1 ms (a Windows wait of 1 ms can be 15).
 * 0: done; 1: timed out; 2: NACK. */
static int DdcWait(DDC *D)
{
    for (ULONG t = 0; t < 1000; t++) {
        ULONG intr;
        Us(20);
        intr = Rd(D->C, MAINUNIT_1_INT_STATUS) & (I2CM_OP_DONE | I2CM_READ_REQUEST | I2CM_NACK_RCVD);
        if (intr) {
            Wr(D->C, MAINUNIT_1_INT_CLEAR, intr);
            return (intr & I2CM_NACK_RCVD) ? 2 : 0;
        }
    }
    return 1;
}

/* DwHdmiI2cRead: one byte at a time ("I2CM_NBYTES > 0 seems broken"). The
 * retry budget is the firmware's (50, a timeout costs 10), and the whole read
 * stops at the deadline so that a missing sink cannot hold the thread. */
static NTSTATUS DdcRead(DDC *D, UCHAR *Buf, ULONG Len)
{
    MW_ADAPTER *a = D->A;
    ULONG raw;

    if (!D->IsRegAddr) {
        D->SlaveReg = 0;
        D->IsRegAddr = TRUE;
    }
    while (Len--) {
        LONG retry;
        int r = 1;
        Mod(D->C, I2CM_INTERFACE_CONTROL0, D->SlaveReg << 12, I2CM_ADDR);
        for (retry = 50; retry > 0;) {
            if (!MwHdmiReadHpd(a, &raw) || Now100ns() > D->Deadline)
                return STATUS_DEVICE_NOT_CONNECTED;
            Mod(D->C, I2CM_INTERFACE_CONTROL0, D->IsSegment ? I2CM_EXT_READ : I2CM_FM_READ, I2CM_WR_MASK);
            r = DdcWait(D);
            if (r == 1) {
                D->Timeouts++;
                Wr(D->C, I2CM_CONTROL0, 0x01);
                Mod(D->C, I2CM_INTERFACE_CONTROL0, 0, I2CM_WR_MASK);
                retry -= 10;
                continue;
            }
            if (r == 2) {
                D->Nacks++;
                Wr(D->C, I2CM_CONTROL0, 0x01);
                Mod(D->C, I2CM_INTERFACE_CONTROL0, 0, I2CM_WR_MASK);
                retry--;
                Ms(10);
                continue;
            }
            break;
        }
        if (retry <= 0)
            return r == 1 ? STATUS_IO_TIMEOUT : STATUS_DEVICE_PROTOCOL_ERROR;
        *Buf++ = (UCHAR)(Rd(D->C, I2CM_RDDATA_0_3) & 0xFF);
        D->SlaveReg++;
        Mod(D->C, I2CM_INTERFACE_CONTROL0, 0, I2CM_WR_MASK);
    }
    D->IsSegment = FALSE;
    return STATUS_SUCCESS;
}

/* DwHdmiI2cWrite. */
static NTSTATUS DdcWrite(DDC *D, const UCHAR *Buf, ULONG Len)
{
    MW_ADAPTER *a = D->A;
    ULONG raw;

    if (!D->IsRegAddr) {
        D->SlaveReg = Buf[0];
        Len--;
        Buf++;
        D->IsRegAddr = TRUE;
    }
    while (Len--) {
        LONG retry;
        int r = 1;
        for (retry = 50; retry > 0;) {
            if (!MwHdmiReadHpd(a, &raw) || Now100ns() > D->Deadline)
                return STATUS_DEVICE_NOT_CONNECTED;
            Wr(D->C, I2CM_WRDATA_0_3, *Buf);
            Mod(D->C, I2CM_INTERFACE_CONTROL0, D->SlaveReg << 12, I2CM_ADDR);
            Mod(D->C, I2CM_INTERFACE_CONTROL0, I2CM_FM_WRITE, I2CM_WR_MASK);
            r = DdcWait(D);
            if (r == 1) {
                D->Timeouts++;
                Wr(D->C, I2CM_CONTROL0, 0x01);
                Mod(D->C, I2CM_INTERFACE_CONTROL0, 0, I2CM_WR_MASK);
                retry -= 10;
                continue;
            }
            if (r == 2) {
                D->Nacks++;
                Wr(D->C, I2CM_CONTROL0, 0x01);
                Mod(D->C, I2CM_INTERFACE_CONTROL0, 0, I2CM_WR_MASK);
                retry--;
                Ms(10);
                continue;
            }
            break;
        }
        Mod(D->C, I2CM_INTERFACE_CONTROL0, 0, I2CM_WR_MASK);
        if (retry <= 0)
            return r == 1 ? STATUS_IO_TIMEOUT : STATUS_DEVICE_PROTOCOL_ERROR;
        Buf++;
        D->SlaveReg++;
    }
    return STATUS_SUCCESS;
}

typedef struct _DDC_MSG {
    UCHAR Addr;
    BOOLEAN Read;
    ULONG Len;
    UCHAR *Buf;
} DDC_MSG;

static void Msg(DDC_MSG *M, UCHAR Addr, BOOLEAN Read, ULONG Len, UCHAR *Buf)
{
    M->Addr = Addr;
    M->Read = Read;
    M->Len = Len;
    M->Buf = Buf;
}

#define DDC_SEGMENT_ADDR    0x30
#define DDC_ADDR            0x50
#define SCDC_ADDR           0x54
#define SCDC_TMDS_CONFIG        0x20
#define SCDC_TMDS_RATIO_40      (1u << 1)
#define SCDC_SCRAMBLING_EN      (1u << 0)
#define SCDC_SCRAMBLER_STATUS   0x21
#define SCDC_SINK_VERSION       0x01
#define SCDC_SOURCE_VERSION     0x02
#define SCDC_STATUS_FLAGS_0     0x40    /* bit 0 clock detected, 1..3 channel 0..2 locked */

/* DwHdmiQpI2cXfer. */
static NTSTATUS DdcXfer(DDC *D, DDC_MSG *M, ULONG N)
{
    UCHAR addr = M[0].Addr;
    NTSTATUS st = STATUS_SUCCESS;

    for (ULONG i = 0; i < N; i++)
        if (M[i].Len == 0)
            return STATUS_NOT_SUPPORTED;
    Mod(D->C, MAINUNIT_1_INT_MASK_N, I2CM_NACK_RCVD | I2CM_OP_DONE, I2CM_NACK_RCVD | I2CM_OP_DONE);
    if (addr == DDC_SEGMENT_ADDR && M[0].Len == 1)
        addr = DDC_ADDR;
    Mod(D->C, I2CM_INTERFACE_CONTROL0, (ULONG)addr << 5, I2CM_SLVADDR);
    D->IsRegAddr = FALSE;
    D->IsSegment = FALSE;
    for (ULONG i = 0; i < N && NT_SUCCESS(st); i++) {
        if (M[i].Addr == DDC_SEGMENT_ADDR && M[i].Len == 1) {
            D->IsSegment = TRUE;
            Mod(D->C, I2CM_INTERFACE_CONTROL1, DDC_SEGMENT_ADDR, I2CM_SEG_ADDR);
            Mod(D->C, I2CM_INTERFACE_CONTROL1, (ULONG)M[i].Buf[0] << 7, I2CM_SEG_PTR);
        } else if (M[i].Read) {
            st = DdcRead(D, M[i].Buf, M[i].Len);
        } else {
            st = DdcWrite(D, M[i].Buf, M[i].Len);
        }
    }
    Mod(D->C, MAINUNIT_1_INT_MASK_N, 0, I2CM_OP_DONE | I2CM_NACK_RCVD);
    return st;
}

static NTSTATUS EdidBlock(DDC *D, ULONG Block, UCHAR *Buf)
{
    UCHAR seg = (UCHAR)(Block >> 1), base = (UCHAR)(Block * 128);
    DDC_MSG m[3];
    ULONG skip = seg > 0 ? 0 : 1;

    Msg(&m[0], DDC_SEGMENT_ADDR, FALSE, 1, &seg);
    Msg(&m[1], DDC_ADDR, FALSE, 1, &base);
    Msg(&m[2], DDC_ADDR, TRUE, 128, Buf);
    return DdcXfer(D, m + skip, 3 - skip);
}

static BOOLEAN BlockOk(const UCHAR *B, ULONG Index)
{
    static const UCHAR header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    UCHAR sum = 0;

    for (ULONG i = 0; i < 128; i++)
        sum = (UCHAR)(sum + B[i]);
    if (Index == 0)
        return sum == 0 && RtlCompareMemory(B, header, sizeof(header)) == sizeof(header);
    /* An extension with a bad checksum is let through, as display.c's
     * EdidLength and Linux do (KVM switches that edit CEA blocks). */
    return TRUE;
}

static NTSTATUS ScdcWrite(DDC *D, UCHAR Reg, UCHAR Val)
{
    UCHAR b[2];
    DDC_MSG m;

    b[0] = Reg;
    b[1] = Val;
    Msg(&m, SCDC_ADDR, FALSE, 2, b);
    return DdcXfer(D, &m, 1);
}

static NTSTATUS ScdcRead(DDC *D, UCHAR Reg, UCHAR *Val)
{
    DDC_MSG m[2];

    Msg(&m[0], SCDC_ADDR, FALSE, 1, &Reg);
    Msg(&m[1], SCDC_ADDR, TRUE, 1, Val);
    return DdcXfer(D, m, 2);
}

/* DwHdmiQpConnectorGetEdid: the base block and up to four extensions, each
 * tried four times if its checksum is bad. PASSIVE_LEVEL, under HwLock.
 * Trace: Edid_Status, Edid_Timeouts, Edid_Nacks, Edid_Ms. */
NTSTATUS MwHdmiReadEdid(MW_ADAPTER *A, UCHAR *Buf, ULONG Max, ULONG *Len)
{
    DDC d;
    NTSTATUS st = STATUS_SUCCESS;
    ULONG ext = 0, b;
    ULONG64 t0 = Now100ns();
    if (A->Hdmi.R68)
        return MwR68ReadEdid(A, Buf, Max, Len);

    *Len = 0;
    if (!MwHdmiPowered(A)) {
        MwLog(A, L"Edid_Status", (ULONG)STATUS_DEVICE_POWERED_OFF);
        return STATUS_DEVICE_POWERED_OFF;
    }
    {
        ULONG gates;
        BOOLEAN on = Clocked(&A->Hdmi, &gates);
        /* R88: the other port's clocks may never have been opened since
         * the firmware; open them (R88Clocks) rather than give up. */
        if (!on && A->Hdmi.R88) {
            MwLog(A, L"Edid_GatesBefore", gates);
            HdmiClocks(&A->Hdmi);
            on = Clocked(&A->Hdmi, &gates);
        }
        MwLog(A, L"Edid_Gates", gates);
        if (!on) {
            MwLog(A, L"Edid_Status", (ULONG)STATUS_DEVICE_NOT_READY);
            return STATUS_DEVICE_NOT_READY;
        }
    }
    RtlZeroMemory(&d, sizeof(d));
    d.A = A;
    d.C = A->Hdmi.Ctl;
    d.Deadline = t0 + 2000 * 10000ull;          /* 2 s for all of it */
    DdcInit(d.C, A->Hdmi.R88);
    for (b = 0; b <= ext && (b + 1) * 128 <= Max; b++) {
        ULONG retry;
        for (retry = 4; retry > 0; retry--) {
            st = EdidBlock(&d, b, Buf + b * 128);
            if (!NT_SUCCESS(st))
                break;
            if (BlockOk(Buf + b * 128, b))
                break;
        }
        if (!NT_SUCCESS(st))
            break;
        if (retry == 0) {
            st = STATUS_DATA_ERROR;
            break;
        }
        if (b == 0)
            ext = min((ULONG)Buf[126], 3u);
        *Len = (b + 1) * 128;
    }
    if (*Len != 0 && !NT_SUCCESS(st) && b > 0)
        st = STATUS_SUCCESS;                    /* the base block and what followed it */
    MwLog(A, L"Edid_Status", (ULONG)st);
    MwLog(A, L"Edid_Timeouts", d.Timeouts);
    MwLog(A, L"Edid_Nacks", d.Nacks);
    MwLog(A, L"Edid_Ms", (ULONG)((Now100ns() - t0) / 10000));
    return st;
}

/* The poll thread's check of a scrambled mode (hpd.c ScrambleCheck), under
 * HwLock. What says the sink still expects scrambling is TMDS_Config
 * (the vendor kernel's test after a plug): a sink that was power cycled or
 * replugged has it back at 0, and is told again. Scrambler_Status is not
 * used: on the AOC Q27B3S2 it read 0 at 1440p100 while TMDS_Config kept
 * 0x03, and rewriting it every 2 s changed nothing. 0: fine, or no
 * answer; 1: lost and the write failed; 2: lost and written again. The
 * status flags (clock detected, channels locked) and Scrambler_Status go
 * to the trace when they change. */
ULONG MwHdmiScrambleCheck(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    DDC d;
    UCHAR cfg = 0, flags = 0, status = 0;
    ULONG gates, seen;
    if (A->Hdmi.R68)
        return 0;

    if (!MwHdmiPowered(A) || !Clocked(H, &gates))
        return 0;
    RtlZeroMemory(&d, sizeof(d));
    d.A = A;
    d.C = H->Ctl;
    d.Deadline = Now100ns() + 300 * 10000ull;
    if (NT_SUCCESS(ScdcRead(&d, SCDC_STATUS_FLAGS_0, &flags)) &&
        NT_SUCCESS(ScdcRead(&d, SCDC_SCRAMBLER_STATUS, &status))) {
        seen = 0x10000u | (ULONG)status << 8 | flags;
        if (seen != H->ScrSeen) {
            H->ScrSeen = seen;
            MwLog(A, L"Scr_Flags", seen);
        }
    }
    if (!NT_SUCCESS(ScdcRead(&d, SCDC_TMDS_CONFIG, &cfg)) || (cfg & 3) == 3)
        return 0;
    /* Read once more: one bad read is not a lost setting. */
    d.Deadline = Now100ns() + 200 * 10000ull;
    if (!NT_SUCCESS(ScdcRead(&d, SCDC_TMDS_CONFIG, &cfg)) || (cfg & 3) == 3)
        return 0;
    MwLog(A, L"Scr_LostCfg", cfg);
    d.Deadline = Now100ns() + 200 * 10000ull;
    return NT_SUCCESS(ScdcWrite(&d, SCDC_TMDS_CONFIG, SCDC_TMDS_RATIO_40 | SCDC_SCRAMBLING_EN)) ? 2 : 1;
}

/* ---- clocks and resets (HdmiTxIomux, without the board's GPIO) ---- */

static void R88Clocks(MW_HDMI *H);

static void HdmiClocks(MW_HDMI *H)
{
    if (H->R88) {
        R88Clocks(H);
        return;
    }
    Wr(H->Cru, CRU_GATE(61), 0x3F0D0000);       /* VOP root and VP clocks */
    Wr(H->Cru, CRU_GATE(62), 0x00030000);       /* DCLK_VP1, DCLK_VP2 */
    Wr(H->Cru, CRU_GATE(63), 0x700B0000);       /* VO0 root, HDCP0 bus clocks */
    Wr(H->Cru, CRU_GATE(64), 0x03800000);       /* HDMI TX */
    Wr(H->Pmu1Cru, 0x800, (1u << 1) << 16);     /* PCLK_HDPTX_APB */
    Wr(H->Pmu1Cru, 0x804, (1u << 13) << 16);    /* CLK_HDMITXHDP */
    Wr(H->Pmu1Cru, 0x814, (1u << 0) << 16);     /* PCLK_PMUPHY_ROOT */
    Hw(H->PhyGrf, GRF_HDPTX_CON0, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN);
    Us(100);
    Wr(H->Cru, CRU_SOFTRST(64), (1u << 9) << 16);       /* SRST_HDMITX0_REF */
    Wr(H->Cru, CRU_SOFTRST(75), (1u << 1) << 16);       /* SRST_LINKSYM_HDMITXPHY0 */
    Wr(H->Pmu1Cru, PMU1CRU_SOFTRST_CON01, (1u << 13) << 16);   /* SRST_HDMITXHDP */
    Ms(5);
}

/* ---- the HDPTX PHY ---- */

static __inline void PhyW(MW_HDMI *H, ULONG Reg, ULONG V)
{
    Wr(H->Phy, PHYR(Reg), V);
}

static __inline void PhyBits(MW_HDMI *H, ULONG Reg, ULONG Mask, ULONG V)
{
    ULONG o = Rd(H->Phy, PHYR(Reg));
    Wr(H->Phy, PHYR(Reg), (o & ~Mask) | (V & Mask));
}

/* The PHY's INIT, CMN and LANE resets (MW_R88_RST_* bits), asserted or
 * released: on the RK3576 all three in PMU1CRU SOFTRST_CON01, one write;
 * on the RK3588 the port's bits in PMU1CRU CON03/CON04. */
static void PhyRst(MW_HDMI *H, ULONG Which, BOOLEAN Assert)
{
    if (H->R88) {
        MW_R88_RST r[2];
        ULONG n = MwR88PhyResets(H->R88Port, Which, r);
        for (ULONG i = 0; i < n; i++)
            Hw(H->Pmu1Cru, r[i].Off, r[i].Mask, Assert ? r[i].Mask : 0);
        return;
    }
    {
        ULONG m = ((Which & MW_R88_RST_INIT) ? HDPTX_INIT_RST : 0) | ((Which & MW_R88_RST_CMN) ? HDPTX_CMN_RST : 0) |
                  ((Which & MW_R88_RST_LANE) ? HDPTX_LANE_RST : 0);
        Hw(H->Pmu1Cru, PMU1CRU_SOFTRST_CON01, m, Assert ? m : 0);
    }
}

/* The PHY's APB reset: PMU1CRU SOFTRST_CON00 on the RK3576, CRU
 * SOFTRST_CON72 (SRST_P_HDPTX0/1) on the RK3588. */
static void PhyApbRst(MW_HDMI *H, BOOLEAN Assert)
{
    if (H->R88)
        Hw(H->Cru, R88H_CRU_SOFTRST(R88H_HDPTX_APB_RST_CON), R88H_HDPTX_APB_RST(H->R88Port),
           Assert ? R88H_HDPTX_APB_RST(H->R88Port) : 0);
    else
        Hw(H->Pmu1Cru, PMU1CRU_SOFTRST_CON00, HDPTX_APB_RST, Assert ? HDPTX_APB_RST : 0);
}

/* HdptxPrePowerUp (RK_HDPTX_QUIESCE_BEFORE_POWERDOWN off, as built). */
static void PhyPrePowerUp(MW_HDMI *H)
{
    PhyApbRst(H, TRUE);
    Us(20);
    PhyApbRst(H, FALSE);
    PhyRst(H, MW_R88_RST_INIT | MW_R88_RST_CMN | MW_R88_RST_LANE, TRUE);
    Hw(H->PhyGrf, GRF_HDPTX_CON0, HDPTX_I_PLL_EN | HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN, 0);
}

/* HdptxPostEnablePll (HDPTX_LOCK_RETRIES 1). */
static NTSTATUS PhyPostEnablePll(MW_HDMI *H, ULONG *Status)
{
    ULONG v = 0;

    Hw(H->PhyGrf, GRF_HDPTX_CON0, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN);
    Us(10);
    PhyRst(H, MW_R88_RST_INIT, FALSE);
    Us(10);
    Hw(H->PhyGrf, GRF_HDPTX_CON0, HDPTX_I_PLL_EN, HDPTX_I_PLL_EN);
    Us(10);
    PhyRst(H, MW_R88_RST_CMN, FALSE);
    Us(50);
    for (ULONG i = 0; i < 50; i++) {
        v = Rd(H->PhyGrf, GRF_HDPTX_STATUS);
        /* R88: CLK_RDY alone, as mainline's rk_hdptx_post_enable_pll and
         * edk2-rk3588 wait; the lock is waited for with the lanes. */
        if ((v & HDPTX_O_PHY_CLK_RDY) && (H->R88 || (v & HDPTX_O_PLL_LOCK_DONE))) {
            *Status = v;
            return STATUS_SUCCESS;
        }
        Us(20);
    }
    *Status = v;
    return STATUS_IO_TIMEOUT;
}

/* HdptxRopllCmnConfig. The fixed part in the firmware's order. */
static const USHORT CmnFixed[][2] = {
    { 0x08, 0x00 }, { 0x09, 0x0c }, { 0x0A, 0x83 }, { 0x0B, 0x06 }, { 0x0C, 0x20 }, { 0x0D, 0xb8 },
    { 0x0E, 0x0f }, { 0x0F, 0x0f }, { 0x10, 0x04 }, { 0x11, 0x01 }, { 0x12, 0x26 }, { 0x13, 0x22 },
    { 0x14, 0x24 }, { 0x15, 0x77 }, { 0x16, 0x08 }, { 0x17, 0x20 }, { 0x18, 0x04 }, { 0x19, 0x48 },
    { 0x1A, 0x01 }, { 0x1B, 0x00 }, { 0x1C, 0x01 }, { 0x1D, 0x64 }, { 0x1E, 0x14 }, { 0x1F, 0x00 },
    { 0x20, 0x00 }, { 0x21, 0x00 }, { 0x22, 0x11 }, { 0x23, 0x00 }, { 0x24, 0x00 }, { 0x25, 0x53 },
    { 0x26, 0x00 }, { 0x27, 0x00 }, { 0x28, 0x01 }, { 0x29, 0x01 }, { 0x2A, 0x00 }, { 0x2B, 0x00 },
    { 0x2C, 0x00 }, { 0x2D, 0x00 }, { 0x2E, 0x04 }, { 0x2F, 0x00 }, { 0x30, 0x20 }, { 0x31, 0x30 },
    { 0x32, 0x0b }, { 0x33, 0x23 }, { 0x34, 0x00 }, { 0x35, 0x00 }, { 0x38, 0x00 }, { 0x39, 0x00 },
    { 0x3A, 0x00 }, { 0x3B, 0x00 }, { 0x3C, 0x80 }, { 0x3D, 0x40 }, { 0x3E, 0x0c }, { 0x3F, 0x83 },
    { 0x40, 0x06 }, { 0x41, 0x20 }, { 0x42, 0x78 }, { 0x43, 0x00 }, { 0x44, 0x46 }, { 0x45, 0x24 },
    { 0x46, 0xdd }, { 0x47, 0x00 }, { 0x48, 0x11 }, { 0x49, 0xfa }, { 0x4A, 0x08 }, { 0x4B, 0x00 },
    { 0x4C, 0x01 }, { 0x4D, 0x64 }, { 0x4E, 0x34 }, { 0x4F, 0x00 }, { 0x50, 0x00 },
};

static NTSTATUS PhyRopllCmnConfig(MW_HDMI *H, const MW_ROPLL *Cfg, ULONG *Status)
{
    Hw(H->PhyGrf, GRF_HDPTX_CON0, HDPTX_MODE_SEL, 0);        /* HDMI, not DP */
    PhyPrePowerUp(H);
    Hw(H->PhyGrf, GRF_HDPTX_CON0, LC_REF_CLK_SEL, 0);
    for (ULONG i = 0; i < ARRAYSIZE(CmnFixed); i++)
        PhyW(H, CmnFixed[i][0], CmnFixed[i][1]);
    PhyW(H, 0x51, Cfg->Mdiv);
    PhyW(H, 0x55, Cfg->MdivAfc);
    PhyW(H, 0x59, (ULONG)Cfg->Pdiv << 4 | Cfg->Refdiv);
    PhyW(H, 0x5A, (ULONG)Cfg->Sdiv << 4);
    PhyW(H, 0x5C, 0x25);
    PhyW(H, 0x5D, 0x0c);
    PhyW(H, 0x5E, 0x4f);
    PhyBits(H, 0x5E, 1u << 6, (ULONG)Cfg->SdmEn << 6);         /* ROPLL_SDM_EN */
    if (!Cfg->SdmEn)
        PhyBits(H, 0x5E, 0xf, 0);
    PhyW(H, 0x5F, 0x01);
    PhyBits(H, 0x64, 1u << 3, (ULONG)Cfg->SdmNumSign << 3);    /* ROPLL_SDM_NUM_SIGN_RBR */
    PhyW(H, 0x65, Cfg->SdmNum);
    PhyW(H, 0x60, Cfg->SdmDeno);
    PhyBits(H, 0x69, 0x7, Cfg->SdcN);                          /* ROPLL_SDC_N_RBR */
    PhyW(H, 0x6C, Cfg->SdcNum);
    PhyW(H, 0x70, Cfg->SdcDeno);
    PhyW(H, 0x6B, 0x04);
    PhyW(H, 0x73, 0x30);
    PhyW(H, 0x74, 0x04);
    PhyW(H, 0x75, 0x20);
    PhyW(H, 0x76, 0x30);
    PhyW(H, 0x77, 0x08);
    PhyW(H, 0x78, 0x0c);
    PhyW(H, 0x79, 0x00);
    PhyW(H, 0x7B, 0x00);
    PhyW(H, 0x7C, 0x00);
    PhyW(H, 0x7D, 0x00);
    PhyW(H, 0x7E, 0x00);
    PhyW(H, 0x7F, 0x00);
    PhyW(H, 0x80, 0x00);
    PhyW(H, 0x81, 0x01);
    PhyW(H, 0x82, 0x04);
    PhyW(H, 0x83, 0x24);
    PhyW(H, 0x84, 0x20);
    PhyW(H, 0x85, 0x03);
    PhyBits(H, 0x86, 0xF0, (ULONG)Cfg->Sdiv << 4);              /* PLL_PCG_POSTDIV_SEL */
    PhyBits(H, 0x86, 0x0E, 0);                                  /* PLL_PCG_CLK_SEL: 8 bpc */
    PhyBits(H, 0x86, 0x01, 0x01);                               /* PLL_PCG_CLK_EN */
    PhyW(H, 0x87, 0x04);
    PhyW(H, 0x89, 0x00);
    PhyW(H, 0x8A, 0x55);
    PhyW(H, 0x8B, 0x25);
    PhyW(H, 0x8C, 0x2c);
    PhyW(H, 0x8D, 0x22);
    PhyW(H, 0x8E, 0x14);
    PhyW(H, 0x8F, 0x20);
    PhyW(H, 0x90, 0x00);
    PhyW(H, 0x91, 0x00);
    PhyW(H, 0x92, 0x00);
    PhyW(H, 0x93, 0x00);
    PhyW(H, 0x95, 0x00);
    PhyW(H, 0x97, 0x02);
    PhyW(H, 0x99, 0x04);
    PhyW(H, 0x9A, 0x11);
    PhyW(H, 0x9B, 0x00);
    return PhyPostEnablePll(H, Status);
}

/* HdptxPostEnableLane (HDPTX_LOCK_RETRIES 1). */
static NTSTATUS PhyPostEnableLane(MW_HDMI *H, ULONG *Status)
{
    ULONG v = 0;

    PhyRst(H, MW_R88_RST_LANE, FALSE);
    Hw(H->PhyGrf, GRF_HDPTX_CON0, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN);
    PhyW(H, 0x207, 0x0f);                       /* four lanes */
    if (!H->R88) {
        /* edk2-rk3576's; neither mainline's rk_hdptx_post_enable_lane nor
         * edk2-rk3588's HdptxPostEnableLane writes these. */
        PhyW(H, 0x301, 0x80);                   /* drivers out of electrical idle */
        PhyW(H, 0x401, 0x80);
        PhyW(H, 0x501, 0x80);
        PhyW(H, 0x601, 0x80);
    }
    Us(200);
    for (ULONG i = 0; i < 50; i++) {
        v = Rd(H->PhyGrf, GRF_HDPTX_STATUS);
        if ((v & HDPTX_O_PHY_RDY) && (v & HDPTX_O_PLL_LOCK_DONE)) {
            *Status = v;
            return STATUS_SUCCESS;
        }
        Us(100);
    }
    *Status = v;
    return STATUS_IO_TIMEOUT;
}

/* HdptxRopllTmdsModeConfig. */
static NTSTATUS PhyTmdsModeConfig(MW_HDMI *H, ULONG BitRate, ULONG *Status)
{
    static const USHORT lane[][2] = {
        { 0x03, 0x0c }, { 0x07, 0x20 }, { 0x0A, 0x17 }, { 0x0B, 0x77 }, { 0x0C, 0x77 }, { 0x0D, 0x77 },
        { 0x0E, 0x38 }, { 0x10, 0x03 }, { 0x11, 0x0f }, { 0x12, 0x00 }, { 0x16, 0x02 }, { 0x1B, 0x01 },
        { 0x1E, 0x02 }, { 0x1F, 0x15 }, { 0x20, 0xa0 },
    };

    PhyW(H, 0x114, 0x00);
    PhyW(H, 0x115, 0x00);
    PhyW(H, 0x116, 0x00);
    PhyW(H, 0x117, 0x00);
    PhyW(H, 0x200, 0x06);
    if (BitRate > 3400000) {
        PhyW(H, 0x201, 0x00);                   /* 1/40 bit rate clock */
        PhyW(H, 0x202, 0x00);
        PhyW(H, 0x203, 0x0f);
        PhyW(H, 0x204, 0xff);
        PhyW(H, 0x205, 0xff);
    } else {
        PhyW(H, 0x201, 0x07);                   /* 1/10 */
        PhyW(H, 0x202, 0xc1);
        PhyW(H, 0x203, 0xf0);
        PhyW(H, 0x204, 0x7c);
        PhyW(H, 0x205, 0x1f);
    }
    PhyW(H, 0x206, 0x07);
    /* Lanes 0..3 at 0x300, 0x400, 0x500, 0x600; the clock lane (3) has
     * 0x0a in LN_LANE_MODE where the data lanes have 0x02. */
    for (ULONG l = 0; l < 4; l++)
        for (ULONG i = 0; i < ARRAYSIZE(lane); i++)
            PhyW(H, 0x300 + l * 0x100 + lane[i][0], (l == 3 && lane[i][0] == 0x1E) ? 0x0a : lane[i][1]);
    for (ULONG l = 0; l < 4; l++)
        PhyW(H, 0x303 + l * 0x100, 0x2f);
    for (ULONG l = 0; l < 4; l++)
        PhyW(H, 0x305 + l * 0x100, 0x03);
    for (ULONG l = 0; l < 4; l++)
        PhyW(H, 0x306 + l * 0x100, 0x1c);
    return PhyPostEnableLane(H, Status);
}

/* ---- VOP2 video port 0 ---- */

static __inline void VopW(MW_HDMI *H, ULONG Off, ULONG V)
{
    Wr(H->Vop, Off, V);
}

/* VP0 into standby at the end of the frame, as Vop2DsiHandoffOsHandler
 * does it: the whole register, STANDBY alone, and DSP_HOLD_VALID in the
 * raw status says when. TRUE if it said so within 50 ms. */
static BOOLEAN VpStandby(MW_HDMI *H)
{
    VopW(H, VOP_VP0_INT_CLR, (VP_INT_DSP_HOLD_VALID << 16) | VP_INT_DSP_HOLD_VALID);
    VopW(H, VP0_DSP_CTRL, MW_VP_DSP_STANDBY);
    VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP0);
    for (ULONG w = 0; w < 500; w++) {
        if (Rd(H->Vop, VOP_VP0_INT_RAW) & VP_INT_DSP_HOLD_VALID) {
            VopW(H, VOP_VP0_INT_CLR, (VP_INT_DSP_HOLD_VALID << 16) | VP_INT_DSP_HOLD_VALID);
            return TRUE;
        }
        Us(100);
    }
    VopW(H, VOP_VP0_INT_CLR, (VP_INT_DSP_HOLD_VALID << 16) | VP_INT_DSP_HOLD_VALID);
    return FALSE;
}

/* The port, the timing and the window, with VP0 in standby; then VP0 out of
 * it (Vop2Init, Vop2SetSmartWin, Vop2Enable). Everything else the firmware
 * programs on VP0 at boot is the same for HDMI and DSI and is left as it
 * is: the mixers and SYS_PD_CTRL, ACM out of bypass, auto gating off, the
 * AXI urgency, BG_DLY, the window's format, AXI IDs, port select and scaler
 * (identity at both sizes). */
static void VpProgram(MW_HDMI *H, const MW_TIMING *T, BOOLEAN Dsi, ULONG FbAddr, ULONG Pitch,
                      const MW_VP_REGS *R)
{
    if (Dsi) {
        /* HDMI0 off the port (EN, CLK_OUT_EN, MUX 0), then MIPI0 on. */
        VopW(H, VOP_HDMI0_IF_CTRL, MW_IF_CFG_DONE_IMD | (R->IfCtrl & 0x30));
        VopW(H, VOP_MIPI0_IF_CTRL, R->IfCtrl);
    } else {
        /* MIPI0 off the port as the firmware's DSI handoff leaves it:
         * CFG_DONE_IMD and PIN_POL 3 (memory: project_tspi3m_uefi_linux_display_touch).
         * Not while HdmiExtend has the panel on VP2: MIPI0 is VP2's then,
         * and this port is VP0. */
        if (H->PanelVp != MW_PANEL_VP2)
            VopW(H, VOP_MIPI0_IF_CTRL, MW_IF_CFG_DONE_IMD | MW_IF_PIN_POL(3));
        VopW(H, VOP_HDMI0_IF_CTRL, R->IfCtrl);
    }
    VopW(H, VP0_CLK_CTRL, R->ClkCtrl);
    /* VP_DSP_CTRL is written once, computed whole (memory:
     * project_rk3576_vop2_single_write), with STANDBY still set. */
    VopW(H, VP0_DSP_CTRL, R->DspCtrl | MW_VP_DSP_STANDBY);
    VopW(H, VP0_DSP_HTOTAL_HS_END, R->HTotalHsEnd);
    VopW(H, VP0_DSP_HACT_ST_END, R->HActStEnd);
    VopW(H, VP0_DSP_VACT_ST_END, R->VActStEnd);
    VopW(H, VP0_DSP_VTOTAL_VS_END, R->VTotalVsEnd);
    VopW(H, VP0_POST_DSP_HACT_INFO, R->PostHAct);
    VopW(H, VP0_POST_DSP_VACT_INFO, R->PostVAct);
    VopW(H, VP0_POST_SCL_FACTOR, R->PostSclFactor);
    VopW(H, VP0_POST_SCL_CTRL, R->PostSclCtrl);
    VopW(H, VP0_PRE_SCAN_HTIMING, R->PreScan);
    VopW(H, VOP_LINE_FLAG0, R->LineFlag);
    /* Esmart0: the framebuffer, its stride in words, the active and display
     * sizes, at the origin. */
    VopW(H, ESMART0_VIR, Pitch / 4);
    VopW(H, ESMART0_YRGB_MST, FbAddr);
    VopW(H, ESMART0_ACT_INFO, ((ULONG)T->VDisplay - 1) << 16 | (((ULONG)T->HDisplay - 1) & 0xFFFF));
    VopW(H, ESMART0_DSP_INFO, ((ULONG)T->VDisplay - 1) << 16 | (((ULONG)T->HDisplay - 1) & 0xFFFF));
    VopW(H, ESMART0_DSP_ST, 0);
    VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP0);
    /* POST_BUF_EMPTY cleared now, so that the one read of the raw status
     * after the mode set (MwHdmiVpRawStatus) says whether VP0 ever ran out
     * of pixels since. A write; the register is not read here. */
    VopW(H, VOP_VP0_INT_CLR, (VP_INT_POST_BUF_EMPTY << 16) | VP_INT_POST_BUF_EMPTY);
    /* Vop2Enable: STANDBY clear, commit, 20 ms. Before the HDMI setup, which
     * needs the pixel clock running (memory: project_rk3576_standby_serror). */
    VopW(H, VP0_DSP_CTRL, R->DspCtrl);
    VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP0);
    Ms(20);
    /* The port set up again: VopGamma's LUT and HwCursor's window back (vop2x.c). */
    MwVxVpOn(CONTAINING_RECORD(H, MW_ADAPTER, Hdmi), 0, R->DspCtrl);
}

/* DCLK_VP0 back on the CRU's dclk_vp0_src (CLKSEL_CON147 bit 11 = 0), gated
 * across the switch as DwHdmiQpSetup step [4] gates it. VP0 must be in
 * standby. With Div, dclk_vp0_src is set to CPLL / Div first (Vop2IfConfig's
 * MIPI0 branch). */
static void DclkToCru(MW_HDMI *H, ULONG Div)
{
    Wr(H->Cru, CRU_GATE(61), 0x20002000);       /* gate DCLK_VP0 */
    Wr(H->Cru, CRU_CLKSEL(147), 0x08000000);    /* DCLK_VP0 = dclk_vp0_src */
    if (Div != 0)
        Wr(H->Cru, CRU_CLKSEL(145), (0x7FFu << 16) | (1u << 8) | (Div - 1));
    Wr(H->Cru, CRU_GATE(61), (1u << 10 | 1u << 13) << 16);      /* ungate src and DCLK_VP0 */
    Us(2000);
}

/* ---- the controller: DwHdmiQpSetup ---- */

typedef struct _MSET {
    MW_ADAPTER *A;
    MW_HDMI *H;
    DDC D;
    ULONG Step;
} MSET;

static void Step(MSET *M, ULONG S)
{
    M->Step = S;
    MwLog(M->A, L"Mset_Step", S);
}

static void Infoframes(MW_HDMI *H, const MW_TIMING *T, const MW_SINK *S, BOOLEAN Hdmi20)
{
    PUCHAR c = H->Ctl;
    mwh_u32 avi[5], vsi[3];
    mwh_u8 cea = T->Vic, hvic = MwHdmiVicOf(cea);

    /* HdmiConfigInfoframes: an HDMI VIC goes in the VSI only, and a VIC
     * above 64 only to an HDMI 2.0 sink. */
    if (hvic > 0 || (!Hdmi20 && cea > 64))
        cea = 0;
    MwAviInfoframe(T, cea, S->RgbQs, avi);
    Wr(c, PKT_AVI_CONTENTS0, avi[0]);
    for (ULONG i = 0; i < 4; i++)
        Wr(c, PKT_AVI_CONTENTS0 + 4 + i * 4, avi[1 + i]);
    Mod(c, PKTSCHED_PKT_CONFIG1, 0, PKTSCHED_AVI_FIELDRATE);
    Mod(c, PKTSCHED_PKT_EN, PKTSCHED_AVI_TX_EN, PKTSCHED_AVI_TX_EN);

    Mod(c, PKTSCHED_PKT_EN, 0, PKTSCHED_VSI_TX_EN);
    if (hvic == 0)
        return;
    MwVsiInfoframe(hvic, vsi);
    Wr(c, PKT_VSI_CONTENTS0, vsi[0]);
    Wr(c, PKT_VSI_CONTENTS0 + 4, vsi[1]);
    Wr(c, PKT_VSI_CONTENTS0 + 8, vsi[2]);
    Wr(c, PKT_VSI_CONTENTS7, 0);
    Mod(c, PKTSCHED_PKT_CONFIG1, 0, PKTSCHED_VSI_FIELDRATE);
    Mod(c, PKTSCHED_PKT_EN, PKTSCHED_VSI_TX_EN, PKTSCHED_VSI_TX_EN);
}

/* [0] interrupts masked, the timer base at 396 MHz; [0b] the I2C master
 * again for it (R88: the timer base and SCL counts left as they are, as
 * in DdcInit); [1b] nothing left scheduled from before; [2] the video
 * data path out of software disable. */
static void CtlPrepare(MW_HDMI *H)
{
    PUCHAR c = H->Ctl;

    Wr(c, MAINUNIT_0_INT_MASK_N, 0);
    Wr(c, MAINUNIT_1_INT_MASK_N, 0);
    if (!H->R88)
        Wr(c, TIMER_BASE_CONFIG0, 0x179A7B00);
    Wr(c, I2CM_CONTROL0, 0x01);
    if (!H->R88) {
        Wr(c, I2CM_SM_SCL_CONFIG0, 0x085c085c);
        Wr(c, I2CM_FM_SCL_CONFIG0, 0x085c085c);
    }
    Mod(c, I2CM_INTERFACE_CONTROL0, 0, I2CM_FM_EN);
    Wr(c, MAINUNIT_1_INT_CLEAR, I2CM_OP_DONE | I2CM_NACK_RCVD);
    Wr(c, PKTSCHED_PKT_EN, 0);
    Wr(c, PKTSCHED_PKT_CONTROL0, 0);
    Mod(c, GLOBAL_SWDISABLE, 0, VIDEO_SWDISABLE);
}

static void R88DclkToPhy(MW_HDMI *H, const MW_VP_REGS *R);

static NTSTATUS HdmiSetup(MSET *M, const MW_TIMING *T, const MW_VP_REGS *R)
{
    MW_HDMI *H = M->H;
    PUCHAR c = H->Ctl;
    ULONG bitrate = T->Clock * 10, st = 0;
    BOOLEAN scr = MwHdmiScrambled(T);
    MW_ROPLL cfg;
    NTSTATUS s;

    if (!MwRopllFor(bitrate, &cfg))
        return STATUS_NOT_SUPPORTED;
    /* Above 340 MHz only scrambled, and only to a sink with SCDC
     * (MwEdidLimitsHf offers such modes on no other). */
    if (scr && !(H->ScrambleSetting && H->Sink.Scdc))
        return STATUS_NOT_SUPPORTED;
    H->Scrambling = FALSE;

    /* [0] to [2] (CtlPrepare); the RK3588 after the PHY PLL. */
    if (!H->R88)
        CtlPrepare(H);

    /* [3] the PHY PLL. */
    Step(M, 3);
    s = PhyRopllCmnConfig(H, &cfg, &st);
    MwLog(M->A, L"Mset_PllStatus", st);
    if (!NT_SUCCESS(s))
        return s;

    /* [4] DCLK_VP0 onto clk_hdmiphy_pixel0, with VP0 in standby across the
     * switch. The firmware reads VP0_DSP_CTRL back here; this writes the
     * value it computed instead (scanout.c's rule). R88: DCLK_VOP2 onto
     * the port's clk_hdmiphy_pixel, VP2 out of standby (R88DclkToPhy). */
    Step(M, 4);
    if (H->R88) {
        R88DclkToPhy(H, R);
        CtlPrepare(H);
    } else {
        VopW(H, VP0_DSP_CTRL, R->DspCtrl | MW_VP_DSP_STANDBY);
        VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP0);
        Ms(20);
        Wr(H->Cru, CRU_GATE(61), 0x20002000);
        Wr(H->Cru, CRU_CLKSEL(147), 0x08000800);
        Wr(H->Cru, CRU_GATE(61), 0x20000000);
        Us(2000);
        VopW(H, VP0_DSP_CTRL, R->DspCtrl);
        VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP0);
        Ms(20);
        MwVxVpOn(CONTAINING_RECORD(H, MW_ADAPTER, Hdmi), 0, R->DspCtrl);
    }

    /* [4d] TMDS, not FRL; [5] RGB, 8 bpc; [6] HDCP2 bypass; [7] HDMI, not
     * DVI (forced, as the firmware does); [7b] no scrambling. R88: the
     * colour format and depth in VO1_GRF_CON3 / CON6 (Rk3588SetColorFormat:
     * RGB, 8 bpc); FRL is never set there. */
    if (H->R88) {
        Hw(H->Vo0Grf, R88H_GRF_VO1_COLOR(H->R88Port), 0xFFu, 0);
    } else {
        Hw(H->Vo0Grf, VO0_GRF_SOC_CON1, 1u << 0, 0);
        Hw(H->Vo0Grf, VO0_GRF_SOC_CON8, 0xFFu << 4, 0);
    }
    Mod(c, HDCP2LOGIC_CONFIG0, HDCP2_BYPASS, HDCP2_BYPASS);
    Mod(c, LINK_CONFIG0, 0, OPMODE_FRL | OPMODE_FRL_4LANES | OPMODE_DVI);
    Wr(c, SCRAMB_CONFIG0, 0);

    /* [7c] an HDMI 2.0 sink: read requests off, and TMDS_CONFIG 0 (1/10
     * clock ratio, no scrambling), three tries. Not fatal. */
    if (H->Sink.Scdc) {
        UCHAR rb = 0xFF;
        NTSTATUS ss = STATUS_UNSUCCESSFUL;
        Step(M, 7);
        M->D.Deadline = KeQueryInterruptTime() + 500 * 10000ull;
        (void)ScdcWrite(&M->D, 0x31, 0x00);
        for (ULONG i = 0; i < 3; i++) {
            ss = ScdcWrite(&M->D, 0x20, 0x00);
            if (NT_SUCCESS(ss))
                break;
            Us(2000);
        }
        if (NT_SUCCESS(ss))
            (void)ScdcRead(&M->D, 0x20, &rb);
        MwLog(M->A, L"Mset_Scdc", NT_SUCCESS(ss) ? rb : (ULONG)ss);
    }

    /* [9] InfoFrames. */
    Mod(c, FRAME_COMPOSER_CONFIG9, KEEPOUT_REKEY_ALWAYS, KEEPOUT_REKEY_CFG);
    Wr(c, FLT_CONFIG0, 0);
    Infoframes(H, T, &H->Sink, H->Sink.Scdc);

    /* [10] the lanes. */
    Step(M, 10);
    s = PhyTmdsModeConfig(H, bitrate, &st);
    MwLog(M->A, L"Mset_LaneStatus", st);
    if (!NT_SUCCESS(s))
        return s;
    Ms(5);

    /* [10b] Above 340 MHz (dw-hdmi-qp's dw_hdmi_qp_set_scrambling, Linux
     * bf01e0353815, which reached 1440p100 on this AOC): TMDS_CONFIG
     * TMDS_Bit_Clock_Ratio and Scrambling_Enable on the sink over SCDC, then
     * the controller's scrambler; the sink takes up to 100 ms to lock to
     * the new clock and data. The lanes are already at 1/40
     * (PhyTmdsModeConfig). */
    if (scr) {
        UCHAR rb = 0xFF, status = 0xFF, flags = 0xFF, ver = 0;
        NTSTATUS ss = STATUS_UNSUCCESSFUL;
        Step(M, 13);
        M->D.Deadline = KeQueryInterruptTime() + 500 * 10000ull;
        /* Source_Version, as the vendor kernel writes it first: the
         * smaller of the sink's and 1. */
        if (NT_SUCCESS(ScdcRead(&M->D, SCDC_SINK_VERSION, &ver)))
            (void)ScdcWrite(&M->D, SCDC_SOURCE_VERSION, ver < 1 ? ver : 1);
        for (ULONG i = 0; i < 3; i++) {
            ss = ScdcWrite(&M->D, SCDC_TMDS_CONFIG, SCDC_TMDS_RATIO_40 | SCDC_SCRAMBLING_EN);
            if (NT_SUCCESS(ss))
                break;
            Us(2000);
        }
        Wr(c, SCRAMB_CONFIG0, SCRAMB_EN);
        Ms(100);
        if (NT_SUCCESS(ss))
            (void)ScdcRead(&M->D, SCDC_TMDS_CONFIG, &rb);
        M->D.Deadline = KeQueryInterruptTime() + 200 * 10000ull;
        (void)ScdcRead(&M->D, SCDC_SCRAMBLER_STATUS, &status);
        (void)ScdcRead(&M->D, SCDC_STATUS_FLAGS_0, &flags);
        MwLog(M->A, L"Mset_ScrScdc", NT_SUCCESS(ss) ? rb : (ULONG)ss);
        MwLog(M->A, L"Mset_ScrStatus", status);
        MwLog(M->A, L"Mset_ScrFlags", flags);
        MwLog(M->A, L"Mset_ScrSinkVer", ver);
        H->Scrambling = TRUE;
        H->ScrSeen = 0;
        H->NextScrCheck = KeQueryInterruptTime() + 3000ull * 10000;
    }

    /* [11] AVMUTE cleared: GCP with CLEAR_AVMUTE, after 50 ms (vendor U-Boot). */
    Ms(50);
    Wr(c, PKTSCHED_PKT_CONTROL0, 2);
    Mod(c, PKTSCHED_PKT_EN, PKTSCHED_GCP_TX_EN, PKTSCHED_GCP_TX_EN);
    return STATUS_SUCCESS;
}

/* ---- audio: DwHdmiQpAudio.c ---- */

static ULONG PllRate(MW_HDMI *H, ULONG Con0, ULONG ModeShift)
{
    ULONG c0, c1, m, p, s;
    SHORT k;
    ULONG64 rate;

    if (((Rd(H->Cru, CRU_MODE_CON00) >> ModeShift) & 0x3) != 1)
        return 0;
    c0 = Rd(H->Cru, Con0);
    c1 = Rd(H->Cru, Con0 + 4);
    k = (SHORT)(Rd(H->Cru, Con0 + 8) & 0xFFFF);
    if (c0 & (1u << 15))
        return 0;
    m = c0 & 0x3FF;
    p = c1 & 0x3F;
    s = (c1 >> 6) & 0x7;
    if (m == 0 || p == 0)
        return 0;
    rate = 24000000ull * m;
    if (k != 0)
        rate = (ULONG64)((LONG64)rate + (LONG64)24000000 * k / 65536);
    return (ULONG)(rate / ((ULONG64)p << s));
}

static ULONG Gcd(ULONG a, ULONG b)
{
    while (b != 0) {
        ULONG t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* mclk_sai6 = 12.288 MHz from clk_audio_frac_0, only if the firmware did not
 * already leave it so (CLKSEL_CON155 [10:8] = 1, divider 1). */
static BOOLEAN AudioMclk(MW_HDMI *H)
{
    const ULONG target = 256u * 48000u;
    ULONG rates[2], sel, num = 0, den = 0;

    if ((Rd(H->Cru, CRU_CLKSEL(155)) & 0xFFF) == (1u << 8))
        return TRUE;
    rates[0] = PllRate(H, CRU_GPLL_CON0, 2);
    rates[1] = PllRate(H, CRU_CPLL_CON0, 8);
    for (sel = 0; sel < 2; sel++) {
        ULONG g;
        if (rates[sel] == 0 || rates[sel] < 20u * target)
            continue;
        g = Gcd(rates[sel], target);
        num = target / g;
        den = rates[sel] / g;
        if (num <= 0xFFFF && den <= 0xFFFF)
            break;
    }
    if (sel == 2)
        return FALSE;
    Hw(H->Cru, CRU_CLKSEL(13), 0x3, sel);
    Wr(H->Cru, CRU_CLKSEL(12), (num << 16) | den);
    Hw(H->Cru, CRU_GATE(1), 1u << 10, 0);
    Hw(H->Cru, CRU_CLKSEL(155), 0xFFF, 1u << 8);
    Hw(H->Cru, CRU_GATE(65), (1u << 7) | (1u << 8) | (1u << 9), 0);
    return TRUE;
}

/* DwHdmiQpAudioProgramController: 48 kHz, 2 channels, 24-bit samples in
 * 32-bit I2S slots from SAI6, CTS from the TMDS rate. */
static ULONG AudioSetup(MW_HDMI *H, const MW_TIMING *T)
{
    PUCHAR c = H->Ctl;
    ULONG cts = MwAudioCts(T->Clock), v;
    const ULONG all = PKTSCHED_ACR_TX_EN | PKTSCHED_AUDS_TX_EN | PKTSCHED_AMD_TX_EN | PKTSCHED_AUDI_TX_EN;

    v = Rd(c, GLOBAL_SWDISABLE);
    Wr(c, GLOBAL_SWDISABLE, v & ~AUDIO_SWDISABLE);
    Wr(c, GLOBAL_SWRESET_REQUEST, AUDIO_SWINIT_P);
    v = Rd(c, PKTSCHED_PKT_EN);
    Wr(c, PKTSCHED_PKT_EN, v & ~all);
    Wr(c, AUDIO_INTERFACE_CONTROL0, 1);         /* AUDIO_FIFO_CLR_P */
    Wr(c, AUDIO_INTERFACE_CONFIG0, 0x15);       /* I2S, FIFO init on overflow, line 0, ASP */
    Wr(c, AUDPKT_ACR_CONTROL0, 6144);
    Wr(c, AUDPKT_ACR_CONTROL1, (cts << 4) | (1u << 1));
    Wr(c, AUDPKT_CHSTATUS_OVR0, 0x00000004);
    Wr(c, AUDPKT_CHSTATUS_OVR1, 0x00000B02);
    Wr(c, AUDPKT_CONTROL0, (1u << 12) | 1u);    /* PBIT_FORCE_EN, CHSTATUS_OVR_EN */
    Wr(c, PKT_AUDI_CONTENTS0, 0x000A0100);
    Wr(c, PKT_AUDI_CONTENTS0 + 4, 0x00000170);
    Wr(c, PKT_AUDI_CONTENTS0 + 8, 0);
    Wr(c, PKT_AUDI_CONTENTS0 + 12, 0);
    v = Rd(c, PKTSCHED_PKT_EN);
    Wr(c, PKTSCHED_PKT_EN, v | PKTSCHED_ACR_TX_EN | PKTSCHED_AUDI_TX_EN);
    v = Rd(c, PKTSCHED_PKT_EN);
    Wr(c, PKTSCHED_PKT_EN, v | PKTSCHED_AUDS_TX_EN);
    return cts;
}

/* ---- the two mode sets ---- */

/* Every VP0 and window value the mode set is about to write, so that the
 * trace says what was programmed without reading the VOP2 back. */
static void LogWritten(MW_ADAPTER *A, const MW_TIMING *T, const MW_VP_REGS *R, ULONG FbAddr, ULONG Pitch)
{
    MwLog(A, L"Mset_W_DspCtrl", R->DspCtrl);
    MwLog(A, L"Mset_W_HTotalHsEnd", R->HTotalHsEnd);
    MwLog(A, L"Mset_W_HActStEnd", R->HActStEnd);
    MwLog(A, L"Mset_W_VTotalVsEnd", R->VTotalVsEnd);
    MwLog(A, L"Mset_W_VActStEnd", R->VActStEnd);
    MwLog(A, L"Mset_W_PostHAct", R->PostHAct);
    MwLog(A, L"Mset_W_PostVAct", R->PostVAct);
    MwLog(A, L"Mset_W_PostScl", R->PostSclFactor | R->PostSclCtrl);
    MwLog(A, L"Mset_W_PreScan", R->PreScan);
    MwLog(A, L"Mset_W_LineFlag", R->LineFlag);
    MwLog(A, L"Mset_W_ClkCtrl", R->ClkCtrl);
    MwLog(A, L"Mset_W_IfCtrl", R->IfCtrl);
    MwLog(A, L"Mset_W_Vir", Pitch / 4);
    MwLog(A, L"Mset_W_YrgbMst", FbAddr);
    MwLog(A, L"Mset_W_ActInfo", ((ULONG)T->VDisplay - 1) << 16 | (((ULONG)T->HDisplay - 1) & 0xFFFF));
}

/* HDMI on VP0 at T, scanning out FbAddr. PASSIVE_LEVEL, HwLock held, flips
 * held off (Hdmi.Busy). Trace: Mset_Step (1 clocks, 2 port, 3 PLL, 4 dclk,
 * 7 SCDC, 10 lanes, 11 audio, 12 done), Mset_Status, Mset_PllStatus,
 * Mset_LaneStatus, Mset_Clock, Mset_Size, Aud_Status, Aud_Cts. */
NTSTATUS MwHdmiModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MSET m;
    MW_VP_REGS r;
    NTSTATUS st;
    BOOLEAN held;
    if (A->Hdmi.R68)
        return MwR68ModeSet(A, T, FbAddr, Pitch);
    if (A->Hdmi.R88)
        return R88ModeSet(A, T, FbAddr, Pitch);

    RtlZeroMemory(&m, sizeof(m));
    m.A = A;
    m.H = H;
    m.D.A = A;
    m.D.C = H->Ctl;
    MwLog(A, L"Mset_Clock", T->Clock);
    MwLog(A, L"Mset_Size", (ULONG)T->HDisplay << 16 | T->VDisplay);
    if (!MwHdmiPowered(A) || !MwTimingUsable(T, 0xFFFFFFFFu)) {
        MwLog(A, L"Mset_Status", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    MwVpRegs(T, FALSE, &r);
    LogWritten(A, T, &r, FbAddr, Pitch);
    Step(&m, 1);
    HdmiClocks(H);
    Step(&m, 2);
    held = VpStandby(H);
    MwLog(A, L"Mset_Hold", held);
    /* The PHY is about to be reset: VP0 off its pixel clock and onto the
     * CRU's first, as on every boot before step [4]. */
    DclkToCru(H, 0);
    VpProgram(H, T, FALSE, FbAddr, Pitch, &r);
    st = HdmiSetup(&m, T, &r);
    if (NT_SUCCESS(st) && H->Audio && H->Sink.IsHdmi && H->Sink.BasicAudio) {
        Step(&m, 11);
        if (AudioMclk(H)) {
            MwLog(A, L"Aud_Cts", AudioSetup(H, T));
            MwLog(A, L"Aud_Status", 1);
        } else {
            MwLog(A, L"Aud_Status", 2);
        }
    } else if (NT_SUCCESS(st)) {
        MwLog(A, L"Aud_Status", H->Audio ? 3 : 0);
    }
    if (NT_SUCCESS(st))
        Step(&m, 12);
    /* HdmiDiag 1: the VP's colour bars in place of the windows. Bars on the
     * monitor: VP0, the port and the HDMI side work and the window or its
     * pixels do not; still black: it is the HDMI side (or AVMUTE). */
    if (NT_SUCCESS(st) && H->Diag == 1) {
        VopW(H, VP0_COLOR_BAR_CTRL, VP0_COLOR_BAR_FW | 1u);
        VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP0);
        MwLog(A, L"Mset_W_ColorBar", VP0_COLOR_BAR_FW | 1u);
    }
    MwLog(A, L"Mset_Status", (ULONG)st);
    return st;
}

/* The one VOP2 read the trace makes: VP0's interrupt raw status, the
 * register the firmware itself reads at the end of DwHdmiQpSetup ([12b])
 * and polls in its DSI handoff. Bit 4 POST_BUF_EMPTY: the timing generator
 * asked for pixels and got none (window fetch failing); bit 6 DSP_HOLD.
 * Called once, 3 s after a mode set. PASSIVE_LEVEL. */
ULONG MwHdmiVpRawStatus(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    if (A->Hdmi.R68)
        return MwR68VpRawStatus(A);

    if (H->Vop == NULL || !MwHdmiPowered(A))
        return 0xFFFFFFFFu;
    return Rd(H->Vop, A->Hdmi.R88 ? R88H_VP_INT_RAW(A->Hdmi.R88HdmiVp) : VOP_VP0_INT_RAW);
}

/* Back to the TaishanPi 3M's panel on MIPI0: the DSI host and the panel were
 * never stopped, only VP0 was taken off them. The panel's timing and clock
 * are the firmware's (Tspi3mDsiPanel.c, Vop2IfConfig: CPLL / 15). Trace:
 * Dsi_Step, Dsi_Status. */
NTSTATUS MwHdmiDsiRestore(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MW_VP_REGS r;
    ULONG div;
    if (A->Hdmi.R68)
        return MwR68DsiRestore(A, FbAddr, Pitch);
    if (A->Hdmi.R88)
        return R88DsiRestore(A, FbAddr, Pitch);

    H->Scrambling = FALSE;          /* HDMI is no longer driven */
    if (!H->HavePanel || !MwHdmiPowered(A)) {
        MwLog(A, L"Dsi_Status", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    div = (1000000 + H->Panel.Clock - 1) / H->Panel.Clock;
    MwVpRegs(&H->Panel, TRUE, &r);
    LogWritten(A, &H->Panel, &r, FbAddr, Pitch);
    MwLog(A, L"Dsi_Step", 1);
    MwLog(A, L"Dsi_Hold", VpStandby(H));
    DclkToCru(H, div);
    MwLog(A, L"Dsi_Step", 2);
    VpProgram(H, &H->Panel, TRUE, FbAddr, Pitch, &r);
    MwLog(A, L"Dsi_Step", 3);
    MwLog(A, L"Dsi_Status", 0);
    return STATUS_SUCCESS;
}

/* ---- HdmiExtend: the panel on VP2 (dual_calc.h, docs/DUAL-DISPLAY.md) ----
 *
 * What Linux runs on this board while HDMI is on VP0: the panel's MIPI0 on
 * VP2, dclk_vp2 = CPLL / 15, one Esmart window on VP2 (Esmart1 here: the
 * vendor kernel used Esmart2, mainline allows Esmart0..3 on VP2, and
 * Esmart1 is on AXI bus 0 like Esmart0, so the IOMMU setup scanout.c
 * already has serves it). Every value is from dual_calc.h, which
 * tests/dual-host checks against the vendor kernel's register dump. As
 * everywhere in this file the VOP2 is written, never read back, except
 * the interrupt raw status the firmware itself polls for DSP_HOLD_VALID. */

#define VOP_VP2_INT_CLR         0x0C4
#define VOP_VP2_INT_RAW         0x0CC
#define VOP_LINE_FLAG2          0x078
#define VP2_BASE                0xE00
#define VOP_CFG_DONE_VP2        0x00048004u
#define DUAL_ESMART             1u      /* Esmart1 */

static __inline void VopList(MW_HDMI *H, const MW_REGW *L, ULONG N)
{
    for (ULONG i = 0; i < N; i++)
        VopW(H, L[i].Off, L[i].Val);
}

/* VP2 into standby at the end of its frame, as VpStandby does VP0. TRUE if
 * DSP_HOLD_VALID said so within 50 ms; a port that never ran says nothing,
 * and is in standby once the write lands anyway. */
static BOOLEAN Vp2Standby(MW_HDMI *H)
{
    VopW(H, VOP_VP2_INT_CLR, (VP_INT_DSP_HOLD_VALID << 16) | VP_INT_DSP_HOLD_VALID);
    VopW(H, VP2_BASE + 0x00, MW_VP_DSP_STANDBY);
    VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP2);
    for (ULONG w = 0; w < 500; w++) {
        if (Rd(H->Vop, VOP_VP2_INT_RAW) & VP_INT_DSP_HOLD_VALID) {
            VopW(H, VOP_VP2_INT_CLR, (VP_INT_DSP_HOLD_VALID << 16) | VP_INT_DSP_HOLD_VALID);
            return TRUE;
        }
        Us(100);
    }
    VopW(H, VOP_VP2_INT_CLR, (VP_INT_DSP_HOLD_VALID << 16) | VP_INT_DSP_HOLD_VALID);
    return FALSE;
}

/* The panel's pixels from VP2 instead of VP0 (FromVp0) or instead of no
 * port at all (HDMI alone had it). PASSIVE_LEVEL, HwLock held, flips held
 * off. VP0 is put in standby only when it was the panel's; when it is
 * HDMI's it is not touched. The DSI host and the panel keep running, as
 * on every panel restore: only the source of their pixels changes. Trace:
 * Dual_P2Step (1 VP2 standby, 2 clock, 3 overlay and window, 4 timing, 5
 * VP0 standby, 6 MIPI0 on VP2, 7 released), Dual_P2Hold, Dual_P2Vp0Hold,
 * Dual_P2Div, Dual_P2Status. */
NTSTATUS MwHdmiPanelToVp2(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch, BOOLEAN FromVp0)
{
    MW_HDMI *H = &A->Hdmi;
    MW_VP_REGS r;
    MW_REGW w[MW_ESMART_WRITES > MW_OVL_WRITES ? MW_ESMART_WRITES : MW_OVL_WRITES];
    MW_REGW en;
    ULONG n, cpll, div;
    const MW_TIMING *T = &H->Panel;
    if (A->Hdmi.R68)
        return MwR68PanelToVp2(A, FbAddr, Pitch, FromVp0);
    if (A->Hdmi.R88) {
        /* HdmiExtend: the panel stays on VP2; only its window back on, if
         * HDMI alone had turned it off. HDMI's mode set on VP0 follows. */
        if (A->Hdmi.R88HdmiVp != R88H_EXT_VP)
            return STATUS_NOT_SUPPORTED;
        MwR88PanelWindow(A, TRUE);
        return STATUS_SUCCESS;
    }

    if (!H->HavePanel || !MwHdmiPowered(A)) {
        MwLog(A, L"Dual_P2Status", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    MwVpRegsPort(T, TRUE, 2, &r);
    /* CPLL as the CRU has it (the firmware takes 1 GHz for granted). */
    cpll = PllRate(H, CRU_CPLL_CON0, 8) / 1000;
    if (cpll == 0)
        cpll = 1000000;
    div = MwDclkDiv(cpll, T->Clock);
    MwLog(A, L"Dual_P2Div", div);
    MwLog(A, L"Dual_P2Step", 1);
    MwLog(A, L"Dual_P2Hold", Vp2Standby(H));

    /* dclk_vp2 with VP2 in standby: running before standby is released
     * (memory: project_rk3576_standby_serror). */
    MwLog(A, L"Dual_P2Step", 2);
    {
        MW_REGW c[MW_DCLK_WRITES];
        n = MwDclkWrites(2, MW_DCLK_CPLL, div, c);
        for (ULONG i = 0; i < n; i++)
            Wr(H->Cru, c[i].Off, c[i].Val);
        Us(2000);
    }

    /* The overlay (Esmart1 as VP2's one layer, the mixers, BG_DLY) and the
     * window on the panel's framebuffer, enabled last. */
    MwLog(A, L"Dual_P2Step", 3);
    n = MwOvlWrites(2, MwEsmartLayerId(DUAL_ESMART, 2), w);
    VopList(H, w, n);
    n = MwEsmartWrites(DUAL_ESMART, 2, T->HDisplay, T->VDisplay, Pitch, FbAddr, w);
    VopList(H, w, n);
    en = MwEsmartEnable(DUAL_ESMART, TRUE);
    VopW(H, en.Off, en.Val);

    /* VP2's timing, STANDBY still set (VP_DSP_CTRL written whole, memory:
     * project_rk3576_vop2_single_write). */
    MwLog(A, L"Dual_P2Step", 4);
    VopW(H, VP2_BASE + 0x0C, r.ClkCtrl);
    VopW(H, VP2_BASE + 0x00, r.DspCtrl | MW_VP_DSP_STANDBY);
    VopW(H, VP2_BASE + 0x48, r.HTotalHsEnd);
    VopW(H, VP2_BASE + 0x4C, r.HActStEnd);
    VopW(H, VP2_BASE + 0x54, r.VActStEnd);
    VopW(H, VP2_BASE + 0x50, r.VTotalVsEnd);
    VopW(H, VP2_BASE + 0x34, r.PostHAct);
    VopW(H, VP2_BASE + 0x38, r.PostVAct);
    VopW(H, VP2_BASE + 0x3C, r.PostSclFactor);
    VopW(H, VP2_BASE + 0x40, r.PostSclCtrl);
    VopW(H, VP2_BASE + 0x30, r.PreScan);
    VopW(H, VOP_LINE_FLAG2, r.LineFlag);
    VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP2);

    /* The panel's port changes over: VP0 let go of first (when it was the
     * panel's), MIPI0 onto VP2, VP2 out of standby. */
    if (FromVp0) {
        MwLog(A, L"Dual_P2Step", 5);
        MwLog(A, L"Dual_P2Vp0Hold", VpStandby(H));
    }
    MwLog(A, L"Dual_P2Step", 6);
    VopW(H, VOP_MIPI0_IF_CTRL, r.IfCtrl);
    MwLog(A, L"Dual_P2IfCtrl", r.IfCtrl);
    VopW(H, VOP_VP2_INT_CLR, (VP_INT_POST_BUF_EMPTY << 16) | VP_INT_POST_BUF_EMPTY);
    VopW(H, VP2_BASE + 0x00, r.DspCtrl);
    VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP2);
    Ms(20);
    MwVxVpOn(A, 2, r.DspCtrl);
    MwLog(A, L"Dual_P2Step", 7);
    MwLog(A, L"Dual_P2Status", 0);
    return STATUS_SUCCESS;
}

/* VP2 let go of: MIPI0 off it (CFG_DONE_IMD and PIN_POL 3, as the HDMI
 * mode set leaves MIPI0), VP2 to standby, Esmart1 off and VP2's layer
 * off. The clocks stay as they are. PASSIVE_LEVEL, HwLock held, flips held
 * off. Trace: Dual_ParkHold. */
void MwHdmiVp2Park(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_REGW w[MW_OVL_WRITES], en;
    ULONG n;
    if (A->Hdmi.R68 || A->Hdmi.R88)
        return;             /* the panel never leaves its port (rk356x.c, and VP2 on the RK3588) */

    if (!MwHdmiPowered(A))
        return;
    VopW(H, VOP_MIPI0_IF_CTRL, MW_IF_CFG_DONE_IMD | MW_IF_PIN_POL(3));
    MwLog(A, L"Dual_ParkHold", Vp2Standby(H));
    en = MwEsmartEnable(DUAL_ESMART, FALSE);
    VopW(H, en.Off, en.Val);
    n = MwOvlWrites(2, 0xF, w);
    VopList(H, w, n);
    VopW(H, VOP_CFG_DONE, VOP_CFG_DONE_VP2);
}

/* ---- the RK3588 (A->Hdmi.R88, rk3588_hdmi_calc.h) ----
 *
 * HDMI0 and HDMI1 each have the controller and HDPTX PHY above; one of
 * them is in use (R88Port), and H->Ctl, H->Phy and H->PhyGrf point at its
 * blocks. Video comes from VP2 through the window the firmware left on
 * it: edk2-rk3588 drives its one output on VP2 (HDMI0, HDMI1 or a DSI
 * panel), and that port, its window and its overlay stay where the
 * firmware put them. A mode set changes VP2's timing, which output VP2
 * feeds (DSP_IF_EN), DCLK_VOP2's parent and the window's buffer and size;
 * the panel's way back writes what the firmware left (R88Snap). Mapped
 * here: SYS_GRF (H->Ioc), VO1_GRF (H->Vo0Grf), VOP_GRF, CRU, PMU1CRU, PMU,
 * the VOP2 and both ports' controller, PHY and PHY GRF. */

enum { R_SYSGRF = 1, R_VO1 = 2, R_VOPGRF = 4, R_CRU = 8, R_PMU1CRU = 16, R_PMU = 32, R_VOP = 64,
       R_CTL0 = 128, R_CTL1 = 256, R_PHY0 = 512, R_PHY1 = 1024, R_PGRF0 = 2048, R_PGRF1 = 4096,
       R_ALL = 8191 };

static const REGION R88Regions[] = {
    { FIELD_OFFSET(MW_HDMI, Ioc), R88H_PA_SYS_GRF, PAGE_SIZE, R_SYSGRF },
    { FIELD_OFFSET(MW_HDMI, Vo0Grf), R88H_PA_VO1_GRF, PAGE_SIZE, R_VO1 },
    { FIELD_OFFSET(MW_HDMI, R88VopGrf), R88H_PA_VOP_GRF, PAGE_SIZE, R_VOPGRF },
    { FIELD_OFFSET(MW_HDMI, Cru), R88H_PA_CRU, PAGE_SIZE, R_CRU },
    { FIELD_OFFSET(MW_HDMI, Pmu1Cru), R88H_PA_PMU1CRU, PAGE_SIZE, R_PMU1CRU },
    { FIELD_OFFSET(MW_HDMI, Pmu), R88H_PA_PMU, PAGE_SIZE, R_PMU },
    { FIELD_OFFSET(MW_HDMI, Vop), R88H_PA_VOP, R88H_VOP_SIZE, R_VOP },
    { FIELD_OFFSET(MW_HDMI, R88Ctl[0]), R88H_PA_HDMI(0), SZ_HDMI, R_CTL0 },
    { FIELD_OFFSET(MW_HDMI, R88Ctl[1]), R88H_PA_HDMI(1), SZ_HDMI, R_CTL1 },
    { FIELD_OFFSET(MW_HDMI, R88Phy[0]), R88H_PA_HDPTX(0), SZ_PHY, R_PHY0 },
    { FIELD_OFFSET(MW_HDMI, R88Phy[1]), R88H_PA_HDPTX(1), SZ_PHY, R_PHY1 },
    { FIELD_OFFSET(MW_HDMI, R88PhyGrf[0]), R88H_PA_HDPTX_GRF(0), PAGE_SIZE, R_PGRF0 },
    { FIELD_OFFSET(MW_HDMI, R88PhyGrf[1]), R88H_PA_HDPTX_GRF(1), PAGE_SIZE, R_PGRF1 },
};

static PUCHAR *R88RegionVa(MW_HDMI *H, ULONG I)
{
    return (PUCHAR *)((PUCHAR)H + R88Regions[I].Field);
}

static NTSTATUS R88Map(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    for (ULONG i = 0; i < ARRAYSIZE(R88Regions); i++) {
        PUCHAR *va = R88RegionVa(H, i);
        if (*va == NULL)
            *va = MapOne(R88Regions[i].Pa, R88Regions[i].Len);
        if (*va != NULL)
            H->Mapped |= R88Regions[i].Bit;
    }
    H->Ctl = H->R88Ctl[H->R88Port & 1];
    H->Phy = H->R88Phy[H->R88Port & 1];
    H->PhyGrf = H->R88PhyGrf[H->R88Port & 1];
    MwLog(A, L"Hpd_Mapped", H->Mapped);
    return H->Mapped == R_ALL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static void R88Unmap(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    for (ULONG i = 0; i < ARRAYSIZE(R88Regions); i++) {
        PUCHAR *va = R88RegionVa(H, i);
        if (*va != NULL) {
            MmUnmapIoSpace(*va, R88Regions[i].Len);
            *va = NULL;
        }
    }
    H->Ctl = H->Phy = H->PhyGrf = NULL;
    H->Mapped = 0;
}

/* PD_VOP and PD_VO1 up (an access to a domain that is off is an external
 * abort), and the VOP2's bus clocks (HCLK_VOP, ACLK_VOP: CLKGATE_CON52
 * bits 8 and 9) running. */
static BOOLEAN R88Powered(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->Mapped != R_ALL)
        return FALSE;
    if ((Rd(H->Pmu, R88H_PMU_REPAIR_STATUS) & (R88H_PD_VOP | R88H_PD_VO1)) != (R88H_PD_VOP | R88H_PD_VO1))
        return FALSE;
    return (Rd(H->Cru, R88H_CRU_GATE(52)) & ((1u << 8) | (1u << 9))) == 0;
}

/* The port's controller and PHY bus clocks ungated (MwR88Gates). Raw: bit
 * i set for each gate word with a gate closed, the port in bit 8. */
static BOOLEAN R88Clocked(MW_HDMI *H, ULONG *Raw)
{
    MW_R88_GATE g[MW_R88_GATES];
    ULONG n = MwR88Gates(H->R88Port, g), raw = (H->R88Port & 1) << 8;

    for (ULONG i = 0; i < n; i++)
        if (g[i].Mask != 0 && (Rd(H->Cru, R88H_CRU_GATE(g[i].Con)) & g[i].Mask) != 0)
            raw |= 1u << i;
    *Raw = raw;
    return (raw & 0xFF) == 0;
}

/* SYS_GRF SOC_STATUS1, as dw_hdmi_qp_rk3588_read_hpd and the firmware's
 * DwHdmiReadHpd read it; HdmiHpdSource picks the bit (MwR88Hpd). Nothing
 * is written: SOC_CON2's HPD interrupt clear and mask stay as the
 * firmware left them, and go to Hpd_Raw (MwR88HpdRaw). */
static BOOLEAN R88ReadHpd(MW_ADAPTER *A, ULONG *Raw)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG st;

    if (!(H->Mapped & R_SYSGRF)) {
        *Raw = 0xFFFFFFFFu;
        return FALSE;
    }
    st = Rd(H->Ioc, R88H_GRF_SOC_STATUS1);
    *Raw = MwR88HpdRaw(st, Rd(H->Ioc, R88H_GRF_SOC_CON2), H->R88Port);
    return MwR88Hpd(st, H->R88Port, H->Source) != 0;
}

/* The poll thread, with nothing connected: the other port when it has a
 * monitor and the one in use has none. Rk3588HdmiPort pins the port. */
ULONG MwR88PortWanted(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG st, p = H->R88Port & 1;

    if (!H->R88 || H->R88Fixed || !(H->Mapped & R_SYSGRF))
        return p;
    st = Rd(H->Ioc, R88H_GRF_SOC_STATUS1);
    if (!MwR88Hpd(st, p, H->Source) && MwR88Hpd(st, p ^ 1, H->Source))
        return p ^ 1;
    return p;
}

/* Port's blocks become H->Ctl, H->Phy and H->PhyGrf. HwLock held, or no
 * other user yet. */
void MwR88UsePort(MW_ADAPTER *A, ULONG Port)
{
    MW_HDMI *H = &A->Hdmi;

    H->R88Port = Port & 1;
    H->Ctl = H->R88Ctl[H->R88Port];
    H->Phy = H->R88Phy[H->R88Port];
    H->PhyGrf = H->R88PhyGrf[H->R88Port];
    MwLog(A, L"R88_Port", H->R88Port);
}

/* The port's gates open and its resets released (the RK3576's HdmiClocks
 * for the RK3588's clocks, mainline clk-rk3588.c and rst-rk3588.c), the
 * VOP2's bus clocks, dclk_vop2_src and DCLK_VOP2 running, the PHY's bias
 * and bandgap on. */
static void R88Clocks(MW_HDMI *H)
{
    MW_R88_GATE g[MW_R88_GATES];
    ULONG n = MwR88Gates(H->R88Port, g), p = H->R88Port;

    for (ULONG i = 0; i < n; i++)
        if (g[i].Mask != 0)
            Wr(H->Cru, R88H_CRU_GATE(g[i].Con), g[i].Mask << 16);
    Wr(H->Cru, R88H_CRU_GATE(52), ((1u << 8) | (1u << 9) | (1u << 12)) << 16);
    Wr(H->Cru, R88H_CRU_GATE(R88H_DCLK_VOP2_GATE), R88H_DCLK_VOP2_GATE_BIT << 16);
    Hw(H->PhyGrf, GRF_HDPTX_CON0, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN, HDPTX_I_BIAS_EN | HDPTX_I_BGR_EN);
    Us(100);
    Wr(H->Cru, R88H_CRU_SOFTRST(61), R88H_RST_HDMITX_REF(p) << 16);
    Wr(H->Cru, R88H_CRU_SOFTRST(73), R88H_RST_HDMIHDP(p) << 16);
    Wr(H->Cru, R88H_CRU_SOFTRST(64), R88H_RST_LINKSYM(p) << 16);
    Ms(5);
    /* HdmiExtend: VP0's clocks too (dclk_vop0_src, DCLK_VOP0). */
    if (H->R88HdmiVp == R88H_EXT_VP)
        Wr(H->Cru, R88H_CRU_GATE(52), (R88H_DCLK_VOP0_SRC_GATE_BIT | R88H_DCLK_VOP_GATE_BIT(0)) << 16);
}

static __inline void R88CfgDoneVp(MW_HDMI *H, ULONG Vp)
{
    VopW(H, VOP_CFG_DONE, MwCfgDone(Vp));
}

static __inline void R88CfgDone(MW_HDMI *H)
{
    R88CfgDoneVp(H, R88H_FW_VP);
}

/* A port into standby at the end of its frame (STANDBY alone, as VpStandby
 * does the RK3576's VP0). TRUE if DSP_HOLD_VALID said so within 50 ms.
 * VP2 for the panel's way back, H->R88HdmiVp for a mode set. */
static BOOLEAN R88VpStandbyOn(MW_HDMI *H, ULONG Vp)
{
    const ULONG clr = (VP_INT_DSP_HOLD_VALID << 16) | VP_INT_DSP_HOLD_VALID;

    VopW(H, R88H_VP_INT_CLR(Vp), clr);
    VopW(H, R88H_VP(Vp) + R88H_VP_DSP_CTRL, R88H_DSP_STANDBY);
    R88CfgDoneVp(H, Vp);
    for (ULONG w = 0; w < 500; w++) {
        if (Rd(H->Vop, R88H_VP_INT_RAW(Vp)) & VP_INT_DSP_HOLD_VALID) {
            VopW(H, R88H_VP_INT_CLR(Vp), clr);
            return TRUE;
        }
        Us(100);
    }
    VopW(H, R88H_VP_INT_CLR(Vp), clr);
    return FALSE;
}

static BOOLEAN R88VpStandby(MW_HDMI *H)
{
    return R88VpStandbyOn(H, R88H_FW_VP);
}

/* DCLK_VOP<Vp>'s parent (R88_DCLK_VOP2_* values, the same for every
 * port), gated across the switch. The port in standby. */
static void R88DclkOn(MW_HDMI *H, ULONG Vp, ULONG Sel)
{
    ULONG gate = R88H_DCLK_VOP_GATE(Vp), bit = R88H_DCLK_VOP_GATE_BIT(Vp), sh = R88H_DCLK_VOP_SHIFT(Vp);

    Wr(H->Cru, R88H_CRU_GATE(gate), (bit << 16) | bit);
    Wr(H->Cru, R88H_CRU_CLKSEL(R88H_DCLK_VOP2_SEL), (3u << (sh + 16)) | ((Sel & 3) << sh));
    Wr(H->Cru, R88H_CRU_GATE(gate), bit << 16);
    Us(2000);
}

static void R88Dclk(MW_HDMI *H, ULONG Sel)
{
    R88DclkOn(H, R88H_FW_VP, Sel);
}

/* HdmiSetup [4] on the RK3588: the PHY PLL runs, so DCLK_VOP<n> onto the
 * port's clk_hdmiphy_pixel (Vop2Dxe: DCLK_VOP2_SEL_CLK_HDMIPHY_PIXEL0/1_O)
 * and the port out of standby (R88VpProgram left it in). VP2, or VP0
 * with HdmiExtend. */
static void R88DclkToPhy(MW_HDMI *H, const MW_VP_REGS *R)
{
    ULONG vp = H->R88HdmiVp;

    R88DclkOn(H, vp, R88H_DCLK_VOP2_PIXEL(H->R88Port));
    VopW(H, R88H_VP(vp) + R88H_VP_DSP_CTRL, R->DspCtrl);
    R88CfgDoneVp(H, vp);
    Ms(20);
    /* The port set up again: VopGamma's LUT and HwCursor's window back (vop2x.c). */
    MwVxVpOn(CONTAINING_RECORD(H, MW_ADAPTER, Hdmi), vp, R->DspCtrl);
}

/* HdmiExtend: the overlay with HDMI's window on VP0 (MwR88DualMix), once.
 * PORT_SEL and LAYER_SEL take effect at once (OVL_CTRL LAYERSEL_REGDONE_IMD,
 * which the firmware set), then each port's config done and PORT_SEL read
 * back, as rk356x.c does it next to the RK3566's lit panel. VP2's layers
 * are not changed. Trace: R88_Mix, R88_MixWait. */
static void R88Overlay(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG i;

    if (H->R88MixOn)
        return;
    VopW(H, R88H_OVL_CTRL, Rd(H->Vop, R88H_OVL_CTRL) | R88H_OVL_REGDONE_IMD);
    VopW(H, R88H_OVL_PORT_SEL, H->R88MixPortSel);
    VopW(H, R88H_OVL_LAYER_SEL, H->R88MixLayerSel);
    R88CfgDoneVp(H, R88H_EXT_VP);
    R88CfgDone(H);
    for (i = 0; i < 500 && Rd(H->Vop, R88H_OVL_PORT_SEL) != H->R88MixPortSel; i++)
        Us(100);
    H->R88MixOn = TRUE;
    MwLog(A, L"R88_Mix", H->R88MixPortSel);
    MwLog(A, L"R88_MixWait", i);
}

/* HdmiExtend: VP0 for HDMI R88Port at T, scanning out FbAddr through
 * R88ExtWin, left in standby. What R88VpProgram does on VP2, on VP0, plus
 * what VP0 never had from the firmware: its BG_DLY (BG_MIX_CTRL), a
 * whole window enable (MwR88EsmartWrites), the overlay. DSP_IF_EN keeps
 * the panel's MIPI on VP2 (MwR88IfEnHdmiOn). */
static void R88Vp0Program(MW_ADAPTER *A, const MW_TIMING *T, const MW_VP_REGS *R, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG vp = R88H_EXT_VP, b = R88H_VP(R88H_EXT_VP), w = R88H_ESMART(H->R88ExtWin), p = H->R88Port, n;
    MW_REGW l[MW_R88_WIN_WRITES];

    H->R88IfCtrl = MwR88IfCtrlHdmi(H->R88IfCtrl, p);
    H->R88IfEn = MwR88IfEnHdmiOn(H->R88IfEn, p, vp);
    MwLog(A, L"R88_W_IfEn", H->R88IfEn);
    MwLog(A, L"R88_W_IfCtrl", H->R88IfCtrl);
    MwLog(A, L"R88_W_SyncPol", MwR88SyncPol(T, p));
    VopW(H, R88H_DSP_IF_CTRL, H->R88IfCtrl);
    VopW(H, R88H_DSP_IF_EN, H->R88IfEn);
    Hw(H->R88VopGrf, R88H_GRF_VOP_CON2, R88H_VOP_GRF_HDMITX_EN(p), R88H_VOP_GRF_HDMITX_EN(p));
    Wr(H->Vo0Grf, R88H_GRF_VO1_CON0, MwR88SyncPol(T, p));
    VopW(H, b + R88H_VP_MIPI_CTRL, 0);
    VopW(H, b + R88H_VP_CLK_CTRL, R->ClkCtrl);
    VopW(H, b + R88H_VP_DSP_CTRL, R->DspCtrl | R88H_DSP_STANDBY);
    VopW(H, b + R88H_VP_HTOTAL_HS_END, R->HTotalHsEnd);
    VopW(H, b + R88H_VP_HACT_ST_END, R->HActStEnd);
    VopW(H, b + R88H_VP_VACT_ST_END, R->VActStEnd);
    VopW(H, b + R88H_VP_VTOTAL_VS_END, R->VTotalVsEnd);
    VopW(H, b + R88H_VP_POST_HACT, R->PostHAct);
    VopW(H, b + R88H_VP_POST_VACT, R->PostVAct);
    VopW(H, b + R88H_VP_POST_SCL, R->PostSclFactor);
    VopW(H, b + R88H_VP_POST_SCL_CTRL, R->PostSclCtrl);
    VopW(H, R88H_BG_MIX_CTRL(vp), R88H_BG_DLY_VP(vp) << 24);
    VopW(H, b + R88H_VP_PRE_SCAN, R->PreScan);
    /* What mainline writes for VP0 and the firmware never did (it never
     * drives VP0): a black background (vop2_crtc_atomic_enable,
     * RK3568_VP_DSP_BG 0), VP0's HDR mix off with an opaque bottom layer
     * (vop2_setup_alpha: RK3568_HDR0_SRC_COLOR_CTRL 0), RGB overlay on VP0
     * (rk3568_vop2_setup_layer_mixer clears OVL_CTRL YUV_MODE(vp)). The
     * first board run showed a uniform light grey on HDMI. */
    VopW(H, b + R88H_VP_DSP_BG, 0);
    VopW(H, R88H_HDR0_SRC_COLOR_CTRL, 0);
    VopW(H, R88H_OVL_CTRL, (Rd(H->Vop, R88H_OVL_CTRL) | R88H_OVL_REGDONE_IMD) & ~R88H_OVL_YUV_MODE(vp));
    VopW(H, R88H_LINE_FLAG(vp), R->LineFlag);
    n = MwR88EsmartWrites(H->R88ExtWin, T->HDisplay, T->VDisplay, Pitch, FbAddr, Rd(H->Vop, w + R88H_WIN_CTRL1),
                          Rd(H->Vop, w + R88H_WIN_AXI_CTRL), l);
    for (ULONG i = 0; i < n; i++)
        VopW(H, l[i].Off, l[i].Val);
    VopW(H, w + R88H_WIN_REGION0_CTRL, H->R88Snap.WinCtrl | 1u);
    R88Overlay(A);
    R88CfgDoneVp(H, vp);
    VopW(H, R88H_VP_INT_CLR(vp), (VP_INT_POST_BUF_EMPTY << 16) | VP_INT_POST_BUF_EMPTY);
}

/* VP2 for HDMI R88Port at T, scanning out FbAddr, left in standby:
 * DSP_IF_EN/CTRL (MwR88IfEnHdmi, MwR88IfCtrlHdmi), the GRFs
 * (rk3588_set_intf_mux), VP2's timing, the firmware's window on FbAddr.
 * Mixers, overlay and BG_DLY stay as the firmware set them for VP2. */
static void R88VpProgram(MW_ADAPTER *A, const MW_TIMING *T, const MW_VP_REGS *R, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG b = R88H_VP(R88H_FW_VP), w = R88H_ESMART(H->R88Win), p = H->R88Port;
    ULONG size = ((ULONG)T->VDisplay - 1) << 16 | (((ULONG)T->HDisplay - 1) & 0xFFFF);

    if (H->R88HdmiVp == R88H_EXT_VP) {
        R88Vp0Program(A, T, R, FbAddr, Pitch);
        return;
    }
    H->R88IfCtrl = MwR88IfCtrlHdmi(H->R88IfCtrl, p);
    H->R88IfEn = MwR88IfEnHdmi(H->R88IfEn, p);
    MwLog(A, L"R88_W_IfEn", H->R88IfEn);
    MwLog(A, L"R88_W_IfCtrl", H->R88IfCtrl);
    MwLog(A, L"R88_W_SyncPol", MwR88SyncPol(T, p));
    VopW(H, R88H_DSP_IF_CTRL, H->R88IfCtrl);
    VopW(H, R88H_DSP_IF_EN, H->R88IfEn);
    Hw(H->R88VopGrf, R88H_GRF_VOP_CON2, R88H_VOP_GRF_HDMITX_EN(p), R88H_VOP_GRF_HDMITX_EN(p));
    Wr(H->Vo0Grf, R88H_GRF_VO1_CON0, MwR88SyncPol(T, p));
    VopW(H, b + R88H_VP_MIPI_CTRL, 0);
    VopW(H, b + R88H_VP_CLK_CTRL, R->ClkCtrl);
    VopW(H, b + R88H_VP_DSP_CTRL, R->DspCtrl | R88H_DSP_STANDBY);
    VopW(H, b + R88H_VP_HTOTAL_HS_END, R->HTotalHsEnd);
    VopW(H, b + R88H_VP_HACT_ST_END, R->HActStEnd);
    VopW(H, b + R88H_VP_VACT_ST_END, R->VActStEnd);
    VopW(H, b + R88H_VP_VTOTAL_VS_END, R->VTotalVsEnd);
    VopW(H, b + R88H_VP_POST_HACT, R->PostHAct);
    VopW(H, b + R88H_VP_POST_VACT, R->PostVAct);
    VopW(H, b + R88H_VP_POST_SCL, R->PostSclFactor);
    VopW(H, b + R88H_VP_POST_SCL_CTRL, R->PostSclCtrl);
    VopW(H, b + R88H_VP_PRE_SCAN, R->PreScan);
    VopW(H, R88H_LINE_FLAG(R88H_FW_VP), R->LineFlag);
    VopW(H, w + R88H_WIN_VIR, Pitch / 4);
    VopW(H, w + R88H_WIN_YRGB_MST, FbAddr);
    VopW(H, w + R88H_WIN_ACT_INFO, size);
    VopW(H, w + R88H_WIN_DSP_INFO, size);
    VopW(H, w + R88H_WIN_DSP_ST, 0);
    VopW(H, w + R88H_WIN_SCL_CTRL, 0);
    VopW(H, w + R88H_WIN_REGION0_CTRL, H->R88Snap.WinCtrl | 1u);
    R88CfgDone(H);
    VopW(H, R88H_VP_INT_CLR(R88H_FW_VP), (VP_INT_POST_BUF_EMPTY << 16) | VP_INT_POST_BUF_EMPTY);
}

/* HDMI R88Port on VP2 at T, from FbAddr. As MwHdmiModeSet: PASSIVE_LEVEL,
 * HwLock held, flips held off; the same Mset_* trace, and R88_* for what
 * is the RK3588's. Order: clocks, VP2 to standby and onto dclk_vop2_src
 * (the PHY is about to be reset), VP2 programmed and kept in standby, the
 * PHY PLL, DCLK_VOP2 onto the PHY and VP2 released, then the controller
 * and the lanes (HdmiSetup). */
static NTSTATUS R88ModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MSET m;
    MW_VP_REGS r;
    NTSTATUS st;

    RtlZeroMemory(&m, sizeof(m));
    m.A = A;
    m.H = H;
    m.D.A = A;
    m.D.C = H->Ctl;
    MwLog(A, L"Mset_Clock", T->Clock);
    MwLog(A, L"Mset_Size", (ULONG)T->HDisplay << 16 | T->VDisplay);
    MwLog(A, L"R88_MsetPort", H->R88Port);
    if (!MwHdmiPowered(A) || !MwTimingUsable(T, 0xFFFFFFFFu) || T->HDisplay > MW_VP0_MAX_W ||
        T->VDisplay > MW_VP0_MAX_H) {
        MwLog(A, L"Mset_Status", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    if (H->R88HdmiVp == R88H_EXT_VP)
        MwR88VpRegsOn(T, H->R88Snap.DspCtrl, R88H_EXT_VP, &r);
    else
        MwR88VpRegs(T, H->R88Snap.DspCtrl, &r);
    LogWritten(A, T, &r, FbAddr, Pitch);
    Step(&m, 1);
    HdmiClocks(H);
    Step(&m, 2);
    MwLog(A, L"Mset_Hold", R88VpStandbyOn(H, H->R88HdmiVp));
    if (H->R88HdmiVp == R88H_EXT_VP)
        Wr(H->Cru, R88H_CRU_CLKSEL(R88H_DCLK_VOP0_SRC_SEL), R88H_DCLK_VOP0_SRC_SAFE);
    R88DclkOn(H, H->R88HdmiVp, R88H_DCLK_VOP2_SRC);
    R88VpProgram(A, T, &r, FbAddr, Pitch);
    st = HdmiSetup(&m, T, &r);
    if (NT_SUCCESS(st) && H->Audio && H->Sink.IsHdmi && H->Sink.BasicAudio) {
        /* The controller's audio; the I2S5/I2S6 clock and path are the
         * firmware's (PcdHdmiAudioPreset). Aud_Status 4. */
        Step(&m, 11);
        MwLog(A, L"Aud_Cts", AudioSetup(H, T));
        MwLog(A, L"Aud_Status", 4);
    } else if (NT_SUCCESS(st)) {
        MwLog(A, L"Aud_Status", H->Audio ? 3 : 0);
    }
    if (NT_SUCCESS(st))
        Step(&m, 12);
    if (NT_SUCCESS(st) && H->Diag == 1) {
        VopW(H, R88H_VP(H->R88HdmiVp) + R88H_VP_COLOR_BAR, H->R88Snap.ColorBar | 1u);
        R88CfgDoneVp(H, H->R88HdmiVp);
        MwLog(A, L"Mset_W_ColorBar", H->R88Snap.ColorBar | 1u);
    }
    MwLog(A, L"Mset_Status", (ULONG)st);
    return st;
}

/* Back to the panel the firmware lit on VP2: everything it left there
 * written back (R88Snap), the window on FbAddr. The DSI host, its PHY and
 * the panel were never touched, nor dclk_vop2_src's rate: only VP2 was
 * taken off them. Trace: Dsi_Step, Dsi_Hold, Dsi_Status. */
static void R88Vp0Park(MW_ADAPTER *A);

static NTSTATUS R88DsiRestore(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG b = R88H_VP(R88H_FW_VP), w = R88H_ESMART(H->R88Win);

    H->Scrambling = FALSE;
    if (!H->R88Dsi || !MwHdmiPowered(A)) {
        MwLog(A, L"Dsi_Status", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    if (H->R88HdmiVp == R88H_EXT_VP) {
        /* HdmiExtend: VP2 never left the panel; HDMI off VP0 instead. */
        R88Vp0Park(A);
        MwR88PanelWindow(A, TRUE);
        MwLog(A, L"Dsi_Status", 0);
        return STATUS_SUCCESS;
    }
    MwLog(A, L"Dsi_Step", 1);
    MwLog(A, L"Dsi_Hold", R88VpStandby(H));
    R88Dclk(H, (H->R88Snap.Clksel112 >> R88H_DCLK_VOP2_SHIFT) & 3);
    MwLog(A, L"Dsi_Step", 2);
    H->R88IfEn = H->R88Snap.IfEn;
    H->R88IfCtrl = H->R88Snap.IfCtrl;
    VopW(H, R88H_DSP_IF_CTRL, H->R88IfCtrl);
    VopW(H, R88H_DSP_IF_EN, H->R88IfEn);
    VopW(H, b + R88H_VP_MIPI_CTRL, H->R88Snap.MipiCtrl);
    VopW(H, b + R88H_VP_CLK_CTRL, H->R88Snap.ClkCtrl);
    VopW(H, b + R88H_VP_DSP_CTRL, H->R88Snap.DspCtrl | R88H_DSP_STANDBY);
    VopW(H, b + R88H_VP_HTOTAL_HS_END, H->R88Snap.HTotalHsEnd);
    VopW(H, b + R88H_VP_HACT_ST_END, H->R88Snap.HActStEnd);
    VopW(H, b + R88H_VP_VACT_ST_END, H->R88Snap.VActStEnd);
    VopW(H, b + R88H_VP_VTOTAL_VS_END, H->R88Snap.VTotalVsEnd);
    VopW(H, b + R88H_VP_POST_HACT, H->R88Snap.PostHAct);
    VopW(H, b + R88H_VP_POST_VACT, H->R88Snap.PostVAct);
    VopW(H, b + R88H_VP_POST_SCL, H->R88Snap.PostScl);
    VopW(H, b + R88H_VP_POST_SCL_CTRL, H->R88Snap.PostSclCtrl);
    VopW(H, b + R88H_VP_PRE_SCAN, H->R88Snap.PreScan);
    VopW(H, R88H_LINE_FLAG(R88H_FW_VP), H->R88Snap.LineFlag);
    VopW(H, w + R88H_WIN_VIR, Pitch / 4);
    VopW(H, w + R88H_WIN_YRGB_MST, FbAddr);
    VopW(H, w + R88H_WIN_ACT_INFO, H->R88Snap.WinAct);
    VopW(H, w + R88H_WIN_DSP_INFO, H->R88Snap.WinDsp);
    VopW(H, w + R88H_WIN_DSP_ST, H->R88Snap.WinSt);
    VopW(H, w + R88H_WIN_REGION0_CTRL, H->R88Snap.WinCtrl);
    R88CfgDone(H);
    VopW(H, R88H_VP_INT_CLR(R88H_FW_VP), (VP_INT_POST_BUF_EMPTY << 16) | VP_INT_POST_BUF_EMPTY);
    VopW(H, b + R88H_VP_DSP_CTRL, H->R88Snap.DspCtrl & ~R88H_DSP_STANDBY);
    R88CfgDone(H);
    Ms(20);
    MwVxVpOn(A, R88H_FW_VP, H->R88Snap.DspCtrl & ~R88H_DSP_STANDBY);
    MwLog(A, L"Dsi_Step", 3);
    MwLog(A, L"Dsi_Status", 0);
    return STATUS_SUCCESS;
}

/* From MwHpdSettings, with HdmiHpd 1 or more on an RK3588: is this path to
 * run, and what did the firmware leave. Reads only (DSP_IF_EN, the
 * windows, OVL_PORT_SEL, VP2's registers, CLKSEL_CON(112), HPD), the
 * registers the firmware and scanout.c's R88Window read themselves. FALSE
 * (and nothing left mapped) when the firmware's output is not one VP2
 * output this path knows, or its window is not found on VP2. Trace:
 * R88_Off (1 not mapped, 2 not powered, 3 the output, 4 the window),
 * R88_IfEn, R88_IfCtrl, R88_FwKind, R88_FwPort, R88_Win, R88_PortSel,
 * R88_DspCtrl, R88_Clksel112, R88_Port, R88_Fixed. */
BOOLEAN MwR88Settings(MW_ADAPTER *A, ULONG Level)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG port = 0, kind = 0, win = 4, sel = 0, why = 0, fb = A->Fb.PhysicAddress.LowPart;
    ULONG b = R88H_VP(R88H_FW_VP), set;
    unsigned fwPort = 0;

    H->R88 = FALSE;
    if (A->Gpu.Soc == NULL || A->Gpu.Soc->Id != MK_SOC_RK3588 || Level == 0)
        return FALSE;
    H->R88 = TRUE;              /* MwHdmiMap and friends take the RK3588's way from here */
    H->R88Port = 0;
    if (!NT_SUCCESS(R88Map(A)))
        why = 1;
    else if (!R88Powered(A))
        why = 2;
    if (why == 0) {
        H->R88IfEn = Rd(H->Vop, R88H_DSP_IF_EN);
        H->R88IfCtrl = Rd(H->Vop, R88H_DSP_IF_CTRL);
        MwLog(A, L"R88_IfEn", H->R88IfEn);
        MwLog(A, L"R88_IfCtrl", H->R88IfCtrl);
        kind = MwR88FwOutput(H->R88IfEn, &fwPort);
        port = fwPort;
        MwLog(A, L"R88_FwKind", kind);
        MwLog(A, L"R88_FwPort", port);
        if (kind == MW_R88_FW_NONE)
            why = 3;
        for (ULONG n = 0; why == 0 && n < 4 && win == 4; n++)
            if ((Rd(H->Vop, R88H_ESMART(n) + R88H_WIN_REGION0_CTRL) & 1) &&
                Rd(H->Vop, R88H_ESMART(n) + R88H_WIN_YRGB_MST) == fb)
                win = n;
        if (why == 0) {
            sel = Rd(H->Vop, R88H_OVL_PORT_SEL);
            MwLog(A, L"R88_Win", win);
            MwLog(A, L"R88_PortSel", sel);
            if (win == 4 || ((sel >> (24 + 2 * win)) & 3) != R88H_FW_VP)
                why = 4;
        }
        if (why == 0) {
            H->R88FwKind = kind;
            H->R88FwPort = port;
            H->R88Dsi = kind == MW_R88_FW_DSI;
            H->R88Win = win;
            H->R88Snap.IfEn = H->R88IfEn;
            H->R88Snap.IfCtrl = H->R88IfCtrl;
            H->R88Snap.DspCtrl = Rd(H->Vop, b + R88H_VP_DSP_CTRL);
            H->R88Snap.MipiCtrl = Rd(H->Vop, b + R88H_VP_MIPI_CTRL);
            H->R88Snap.ColorBar = Rd(H->Vop, b + R88H_VP_COLOR_BAR);
            H->R88Snap.ClkCtrl = Rd(H->Vop, b + R88H_VP_CLK_CTRL);
            H->R88Snap.PreScan = Rd(H->Vop, b + R88H_VP_PRE_SCAN);
            H->R88Snap.PostHAct = Rd(H->Vop, b + R88H_VP_POST_HACT);
            H->R88Snap.PostVAct = Rd(H->Vop, b + R88H_VP_POST_VACT);
            H->R88Snap.PostScl = Rd(H->Vop, b + R88H_VP_POST_SCL);
            H->R88Snap.PostSclCtrl = Rd(H->Vop, b + R88H_VP_POST_SCL_CTRL);
            H->R88Snap.HTotalHsEnd = Rd(H->Vop, b + R88H_VP_HTOTAL_HS_END);
            H->R88Snap.HActStEnd = Rd(H->Vop, b + R88H_VP_HACT_ST_END);
            H->R88Snap.VTotalVsEnd = Rd(H->Vop, b + R88H_VP_VTOTAL_VS_END);
            H->R88Snap.VActStEnd = Rd(H->Vop, b + R88H_VP_VACT_ST_END);
            H->R88Snap.LineFlag = Rd(H->Vop, R88H_LINE_FLAG(R88H_FW_VP));
            H->R88Snap.Clksel112 = Rd(H->Cru, R88H_CRU_CLKSEL(R88H_DCLK_VOP2_SEL));
            H->R88Snap.WinCtrl = Rd(H->Vop, R88H_ESMART(win) + R88H_WIN_REGION0_CTRL);
            H->R88Snap.WinVir = Rd(H->Vop, R88H_ESMART(win) + R88H_WIN_VIR);
            H->R88Snap.WinAct = Rd(H->Vop, R88H_ESMART(win) + R88H_WIN_ACT_INFO);
            H->R88Snap.WinDsp = Rd(H->Vop, R88H_ESMART(win) + R88H_WIN_DSP_INFO);
            H->R88Snap.WinSt = Rd(H->Vop, R88H_ESMART(win) + R88H_WIN_DSP_ST);
            MwLog(A, L"R88_DspCtrl", H->R88Snap.DspCtrl);
            MwLog(A, L"R88_ClkCtrl", H->R88Snap.ClkCtrl);
            MwLog(A, L"R88_Clksel112", H->R88Snap.Clksel112);
            MwLog(A, L"R88_WinCtrl", H->R88Snap.WinCtrl);
        }
    }
    if (why != 0) {
        MwLog(A, L"R88_Off", why);
        R88Unmap(A);
        H->R88 = FALSE;
        return FALSE;
    }
    /* The HDMI port: Rk3588HdmiPort 0 or 1 pins it; without it the
     * firmware's on an HDMI boot, and next to a panel the one with a
     * monitor (HDMI1 when both or neither have one). */
    H->Source = MwSetting(A, L"HdmiHpdSource", 0);
    set = MwSetting(A, L"Rk3588HdmiPort", 0xFFFFFFFFu);
    H->R88Fixed = set <= 1;
    if (H->R88Fixed) {
        port = set;
    } else if (!H->R88Dsi) {
        port = H->R88FwPort;
    } else {
        ULONG st = Rd(H->Ioc, R88H_GRF_SOC_STATUS1);
        port = (MwR88Hpd(st, 0, H->Source) && !MwR88Hpd(st, 1, H->Source)) ? 0 : 1;
    }
    MwR88UsePort(A, port);
    MwLog(A, L"R88_Fixed", H->R88Fixed);
    MwLog(A, L"R88_Dsi", H->R88Dsi);
    /* HdmiExtend (hpd.c decides whether it runs): HDMI's window and the
     * overlay that puts it on VP0 next to the panel. Trace: R88_LayerSel,
     * R88_DualWin, R88_DualOff (MW_R88_DUAL_*). */
    H->R88HdmiVp = R88H_FW_VP;
    H->R88ExtWin = 4;
    H->R88MixOn = FALSE;
    H->R88PanelD3 = FALSE;
    H->R88DualWhy = 0xFF;
    if (H->R88Dsi) {
        ULONG ls = Rd(H->Vop, R88H_OVL_LAYER_SEL);
        unsigned ew = 4;
        mwh_u32 nps = 0, nls = 0;
        H->R88DualWhy = MwR88DualMix(sel, ls, win, &ew, &nps, &nls);
        H->R88ExtWin = ew;
        H->R88MixPortSel = nps;
        H->R88MixLayerSel = nls;
        H->R88MixOn = H->R88DualWhy == MW_R88_DUAL_OK && nps == sel && nls == ls;
        MwLog(A, L"R88_LayerSel", ls);
        MwLog(A, L"R88_DualWin", ew);
        MwLog(A, L"R88_DualOff", H->R88DualWhy);
    }
    return TRUE;
}

/* ---- the RK3588 with HdmiExtend: HDMI on VP0, the panel stays on VP2 ----
 *
 * hpd.c's dual steps map onto this hardware as: "panel on VP0" (the panel
 * alone) and "panel on VP2" (both) are both the panel on VP2 as the
 * firmware left it; "panel off" (HDMI alone) is its window off and its
 * backlight off. HDMI is always on VP0 (R88Vp0Program); the panel alone
 * again parks VP0 (R88Vp0Park). VP2, its clock, MIPI and the DSI host are
 * never written, only the panel window's enable. */

/* VP0 let go of: to standby, HDMI's window off, no HDMI output on VP0.
 * The PHY, the controller and the overlay stay as they are. HwLock held,
 * flips held off. Trace: R88_ParkHold. */
static void R88Vp0Park(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    MwLog(A, L"R88_ParkHold", R88VpStandbyOn(H, R88H_EXT_VP));
    if (H->R88ExtWin < 4)
        VopW(H, R88H_ESMART(H->R88ExtWin) + R88H_WIN_REGION0_CTRL, H->R88Snap.WinCtrl & ~1u);
    H->R88IfEn = MwR88IfEnHdmiOff(H->R88IfEn, R88H_EXT_VP);
    VopW(H, R88H_DSP_IF_EN, H->R88IfEn);
    R88CfgDoneVp(H, R88H_EXT_VP);
    MwLog(A, L"R88_W_IfEn", H->R88IfEn);
}

/* The panel's window (the firmware's, on VP2) on or off, with HdmiExtend
 * only. Nothing else on VP2 changes. HwLock held. Trace: R88_PanelWin. */
void MwR88PanelWindow(MW_ADAPTER *A, BOOLEAN On)
{
    MW_HDMI *H = &A->Hdmi;

    if (!H->R88 || H->R88HdmiVp != R88H_EXT_VP || !MwHdmiPowered(A))
        return;
    VopW(H, R88H_ESMART(H->R88Win) + R88H_WIN_REGION0_CTRL, On ? H->R88Snap.WinCtrl | 1u : H->R88Snap.WinCtrl & ~1u);
    R88CfgDone(H);
    MwLog(A, L"R88_PanelWin", On);
}

/* HdmiExtend's state as the hardware has it, once after a mode set (hpd.c
 * Chk1, 3 s later) and at a blanking event: <Prefix>_<name>. Reads only,
 * of registers this file writes. W*: HDMI's window (R88ExtWin); Vp0*:
 * VP0; Ovl*, Hdr0, BgMix0, IfEn: the overlay and the outputs; Mmu*Dte,
 * Mmu*St, Mmu*Fault: both VOP2 IOMMU instances; S2Addr the last flip of
 * source 1 and S2Pte our IOMMU entry for it (0: none); Cru*: dclk_vop0. */
void MwR88Readback(MW_ADAPTER *A, PCWSTR Prefix)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG w = R88H_ESMART(H->R88ExtWin & 3), b = R88H_VP(R88H_EXT_VP), d0 = 0, d1 = 0, f = 0;
    struct { PCWSTR N; ULONG V; } v[48];
    ULONG k = 0;
    WCHAR buf[48];
    UNICODE_STRING us;

    if (!H->R88 || H->R88HdmiVp != R88H_EXT_VP || H->R88ExtWin > 3 || !MwHdmiPowered(A))
        return;
#define RB(n, off) do { v[k].N = n; v[k].V = Rd(H->Vop, off); k++; } while (0)
    RB(L"WCtrl0", w + R88H_WIN_CTRL0);
    RB(L"WCtrl1", w + R88H_WIN_CTRL1);
    RB(L"WAxi", w + R88H_WIN_AXI_CTRL);
    RB(L"WRegion0", w + R88H_WIN_REGION0_CTRL);
    RB(L"WMst", w + R88H_WIN_YRGB_MST);
    RB(L"WVir", w + R88H_WIN_VIR);
    RB(L"WAct", w + R88H_WIN_ACT_INFO);
    RB(L"WDsp", w + R88H_WIN_DSP_INFO);
    RB(L"WSt", w + R88H_WIN_DSP_ST);
    RB(L"WScl", w + R88H_WIN_SCL_CTRL);
    RB(L"WSclF", w + R88H_WIN_SCL_FACTOR);
    RB(L"WKey", w + R88H_WIN_COLOR_KEY);
    RB(L"Vp0Ctrl", b + R88H_VP_DSP_CTRL);
    RB(L"Vp0Bar", b + R88H_VP_COLOR_BAR);
    RB(L"Vp0Clk", b + R88H_VP_CLK_CTRL);
    RB(L"Vp0Bg", b + R88H_VP_DSP_BG);
    RB(L"Vp0Pre", b + R88H_VP_PRE_SCAN);
    RB(L"Vp0HAct", b + R88H_VP_HACT_ST_END);
    RB(L"Vp0Bcsh", b + R88H_VP_BCSH_CTRL);
    RB(L"Vp0Bcs", b + R88H_VP_BCSH_CTRL + 4);
    RB(L"Vp0BcshH", b + R88H_VP_BCSH_CTRL + 8);
    RB(L"Vp0BcshBar", b + R88H_VP_BCSH_CTRL + 12);
    RB(L"Vp0Raw", R88H_VP_INT_RAW(R88H_EXT_VP));
    RB(L"OvlCtrl", R88H_OVL_CTRL);
    RB(L"OvlLayer", R88H_OVL_LAYER_SEL);
    RB(L"OvlPort", R88H_OVL_PORT_SEL);
    RB(L"Hdr0", R88H_HDR0_SRC_COLOR_CTRL);
    RB(L"BgMix0", R88H_BG_MIX_CTRL(0));
    RB(L"IfEn", R88H_DSP_IF_EN);
    RB(L"IfCtrl", R88H_DSP_IF_CTRL);
    RB(L"PanelWin", R88H_ESMART(H->R88Win) + R88H_WIN_REGION0_CTRL);
#undef RB
    v[k].N = L"Cru111"; v[k++].V = Rd(H->Cru, R88H_CRU_CLKSEL(R88H_DCLK_VOP0_SRC_SEL));
    v[k].N = L"Cru112"; v[k++].V = Rd(H->Cru, R88H_CRU_CLKSEL(R88H_DCLK_VOP2_SEL));
    v[k].N = L"CruGate52"; v[k++].V = Rd(H->Cru, R88H_CRU_GATE(52));
    v[k].N = L"Mmu0St"; v[k++].V = MwScanMmuStatus(A, 0, &f);
    v[k].N = L"Mmu0Fault"; v[k++].V = f;
    v[k].N = L"Mmu1St"; v[k++].V = MwScanMmuStatus(A, 1, &f);
    v[k].N = L"Mmu1Fault"; v[k++].V = f;
    v[k].N = L"S2Pte"; v[k++].V = MwScanDiag(A, H->S2.ScanAddr.LowPart, &d0, &d1);
    v[k].N = L"S2Addr"; v[k++].V = H->S2.ScanAddr.LowPart;
    v[k].N = L"MmuDte"; v[k++].V = d0 == d1 ? d0 : 0xFFFFFFFFu;
    v[k].N = L"BlOff"; v[k++].V = A->BlOff ? 1u : 0u;
    v[k].N = L"PanelD3"; v[k++].V = H->R88PanelD3 ? 1u : 0u;
    for (ULONG i = 0; i < k; i++) {
        RtlInitEmptyUnicodeString(&us, buf, sizeof(buf));
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&us, L"%ws_%ws", Prefix, v[i].N)))
            MwLog(A, buf, v[i].V);
    }
}

/* HdmiDuplicate: the second display's window (HDMI's R88ExtWin on VP0, or
 * DP's Esmart1 on VP1) on Fb, Pitch bytes a line: scaled as S says
 * (MwR88CloneScale), or with S NULL unscaled at W x H as a mode set leaves
 * it (MwR88EsmartWrites). REGION0_CTRL is not touched (no pre-scale).
 * HwLock held, flips held off. Trace: R88_CloneWin (DSP_INFO, 0 unscaled). */
void MwR88CloneWin(MW_ADAPTER *A, ULONG Tgt, const MW_R88_SCL *S, UINT W, UINT H2, ULONG Fb, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG win, vp, b, size = ((ULONG)H2 - 1) << 16 | (((ULONG)W - 1) & 0xFFFF);

    if (Tgt == MW_DUAL_HDMI) {
        if (H->R88ExtWin > 3)
            return;
        win = H->R88ExtWin;
        vp = R88H_EXT_VP;
    } else {
        win = R88D_ESMART;
        vp = R88D_VP;
    }
    if (!MwHdmiPowered(A))
        return;
    b = R88H_ESMART(win);
    VopW(H, b + R88H_WIN_VIR, Pitch / 4);
    VopW(H, b + R88H_WIN_YRGB_MST, Fb);
    VopW(H, b + R88H_WIN_ACT_INFO, S != NULL ? S->ActInfo : size);
    VopW(H, b + R88H_WIN_DSP_INFO, S != NULL ? S->DspInfo : size);
    VopW(H, b + R88H_WIN_DSP_ST, S != NULL ? S->DspSt : 0);
    VopW(H, b + R88H_WIN_SCL_FACTOR, S != NULL ? S->SclFactor : 0x10001000u);
    VopW(H, b + R88H_WIN_SCL_CTRL, S != NULL ? S->SclCtrl : 0);
    R88CfgDoneVp(H, vp);
    MwLog(A, L"R88_CloneWin", S != NULL ? S->DspInfo : 0);
}

/* hpd.c DualBind's window for a target (MwR88DualWin). */
int MwR88Win(MW_ADAPTER *A, ULONG Target, MW_DUAL_WIN *W)
{
    MW_HDMI *H = &A->Hdmi;
    return MwR88DualWin(Target, H->PanelVp, H->R88Win, H->R88ExtWin, W);
}

/* The panel's timing as VP2 ran it at start (hpd.c: H->Panel); never
 * programmed from this, the way back writes R88Snap. */
BOOLEAN MwR88PanelTiming(MW_ADAPTER *A, MW_TIMING *T)
{
    MW_HDMI *H = &A->Hdmi;

    RtlZeroMemory(T, sizeof(*T));
    if (!H->R88 || !H->R88Dsi)
        return FALSE;
    T->Clock = A->TimingPixelRate / 1000;
    return T->Clock != 0 && MwR68TimingFromVp(H->R88Snap.HTotalHsEnd, H->R88Snap.HActStEnd,
                                              H->R88Snap.VTotalVsEnd, H->R88Snap.VActStEnd, T) != 0;
}
