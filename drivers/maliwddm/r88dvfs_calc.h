/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The RK3588's GPU clock at run time (GpuDvfs, r88dvfs.c), the decisions
 * only: no register is touched here. Plain C with no WDK header, so that
 * tests/r88dvfs-host builds it.
 *
 * Steps. clk_gpu_src is CRU_CLKSEL_CON158, mux in [7:5] (0 GPLL, 1 CPLL),
 * divider minus one in [4:0] (mainline clk-rk3588.c, COMPOSITE
 * CLK_GPU_SRC). The steps are the integer divisions of GPLL (1188 MHz):
 * /6 198, /4 297, /3 396, /2 594, and CPLL (1500 MHz) / 2 = 750, each kept
 * only when it is at or below the top (GpuClkR88) and the rail covers it.
 * The rates are computed from the PLLs as the CRU has them, never assumed.
 *
 * Supply. Mainline rk3588-opp.dtsi's gpu_opp_table: 300 to 600 MHz at
 * 675 mV, 700 at 700, 800 at 750, 900 at 800, 1000 at 850. A rate needs
 * the voltage of the lowest operating point at or above it, so 750 MHz
 * needs 750 mV (the 800 MHz point). The TaishanPi 4M's firmware sets
 * vdd_gpu_s0 (RK806 BUCK1) to 750 mV and nothing changes it; this driver
 * never writes the PMIC (voltage scaling is out of scope: BUCK1 sits on
 * the PMIC's SPI bus with the other rails).
 *
 * Load. panthor_devfreq.c: busy and idle time since the last sample, every
 * 50 ms, judged by devfreq's simple_ondemand (governor_simpleondemand.c)
 * with panthor's thresholds, upthreshold 45 and downdifferential 5. The
 * target is then rounded up to the lowest step at or above it
 * (devfreq_recommended_opp, a ceiling), else the highest.
 *
 * Caps. The governor's choice is never above the lowest of:
 *   - the temperature cap: mainline rk3588-base.dtsi gpu-thermal, gpu-alert
 *     85 C passive with 2 C hysteresis. Once a second: at or above 85 C one
 *     step down, below 83 C one step up, in between it stays. Three
 *     readings in a row that are not a temperature count as hot;
 *   - the OS cap: Windows' passive cooling (GUID_THERMAL_COOLING_INTERFACE)
 *     gives a percentage, 100 no limit; the highest step at or below that
 *     share of the top step, rounded down, at least the lowest step;
 *   - without a running TSADC, the highest step at or below 600 MHz: no
 *     clock above mainline's 675 mV points without a temperature guard.
 * Stable power (DxgkDdiSetStablePowerState) pins the highest step at or
 * below 600 MHz instead of following the load; the caps still apply.
 *
 * No temperature, no clock (a hard rule, whatever GpuDvfs says): firmware
 * that does not start the TSADC (upstream edk2-rk3588 leaves the GPU at
 * 300 MHz on its PVTPLL) gives no way to throttle, so the start leaves the
 * firmware's clock unless GpuClkR88 is set explicitly (MwR88StartMhz), and
 * the governor stays off. A sensor that read once and then stops reading
 * (MW_DV_INVALID_LIMIT samples in a row) drops the clock to the lowest
 * step at once (MwDvSensorStep, and MwDvThermStep's cap goes to 0).
 */
#pragma once

#ifdef _MSC_VER
#define MW_DV_INLINE static __inline
#else
#define MW_DV_INLINE static inline
#endif

#define MW_DV_MAX_STEPS         5u
#define MW_DV_PERIOD_MS         50u         /* panthor_devfreq.c polling_ms */
#define MW_DV_THERM_PERIOD_MS   1000u
#define MW_DV_UPTHRESHOLD       45u         /* panthor_devfreq.c */
#define MW_DV_DOWNDIFFERENTIAL  5u
#define MW_DV_ALERT_MC          85000L      /* rk3588-base.dtsi gpu-alert */
#define MW_DV_HYST_MC           2000L
#define MW_DV_CRIT_MC           115000L     /* gpu-crit, the firmware's */
#define MW_DV_INVALID_LIMIT     3u
#define MW_DV_UNGUARDED_HZ      600000000ul
#define MW_DV_FW_RAIL_UV        750000ul    /* TaishanPi 4M: BUCK1 = vdd_gpu_s0 */

#define MW_DV_SETTING_ABSENT    0xFFFFFFFFul
#define MW_DV_START_DEFAULT_MHZ 750ul       /* GpuClkR88's default */

/* GpuDvfs. */
#define MW_DV_MODE_OFF          0u          /* the fixed clock, as before */
#define MW_DV_MODE_ONDEMAND     1u          /* load governor and caps */
#define MW_DV_MODE_CAPS         2u          /* top step, caps only */

typedef struct {
    unsigned long Sel;          /* CLKSEL158 low byte, MwClkVal(mux, div) */
    unsigned long Hz;
} MW_DV_STEP;

/* Mainline gpu_opp_table: the voltage a rate needs, 0 above 1 GHz. */
MW_DV_INLINE unsigned long MwDvRequiredUv(unsigned long Hz)
{
    static const struct { unsigned long Mhz, Uv; } opp[] = {
        { 300, 675000 }, { 400, 675000 }, { 500, 675000 }, { 600, 675000 },
        { 700, 700000 }, { 800, 750000 }, { 900, 800000 }, { 1000, 850000 },
    };
    unsigned long mhz = (Hz + 999999ul) / 1000000ul;

    for (unsigned i = 0; i < sizeof(opp) / sizeof(opp[0]); i++)
        if (opp[i].Mhz >= mhz)
            return opp[i].Uv;
    return 0;
}

/* A PLL rate this driver divides from: 800 MHz to 1.6 GHz, else unknown. */
MW_DV_INLINE int MwDvPllSane(unsigned long Hz)
{
    return Hz >= 800000000ul && Hz <= 1600000000ul;
}

/* The step table, ascending: GPLL / 6, 4, 3, 2 and CPLL / 2, each at or
 * below TopHz and covered by RailUv. Returns the count (0 when GPLL is not
 * sane: then nothing is switched). */
MW_DV_INLINE unsigned MwDvBuildSteps(unsigned long Gpll, unsigned long Cpll, unsigned long TopHz,
                                     unsigned long RailUv, MW_DV_STEP Out[MW_DV_MAX_STEPS])
{
    static const struct { unsigned Mux, Div; } cand[] = { { 0, 6 }, { 0, 4 }, { 0, 3 }, { 0, 2 }, { 1, 2 } };
    unsigned n = 0;

    if (!MwDvPllSane(Gpll))
        return 0;
    for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
        unsigned long pll = cand[i].Mux == 0 ? Gpll : Cpll;
        unsigned long hz, need;

        if (!MwDvPllSane(pll))
            continue;
        hz = pll / cand[i].Div;
        need = MwDvRequiredUv(hz);
        if (hz > TopHz || need == 0 || need > RailUv)
            continue;
        if (n != 0 && hz <= Out[n - 1].Hz)
            continue;               /* ascending, no duplicates */
        Out[n].Sel = ((unsigned long)cand[i].Mux << 5) | (cand[i].Div - 1u);
        Out[n].Hz = hz;
        n++;
    }
    return n;
}

/* The index of the step whose Sel is Sel, or -1. */
MW_DV_INLINE int MwDvFindSel(const MW_DV_STEP *S, unsigned N, unsigned long Sel)
{
    for (unsigned i = 0; i < N; i++)
        if (S[i].Sel == (Sel & 0xFFu))
            return (int)i;
    return -1;
}

/* The highest step at or below Hz; 0 (the lowest) when none is. */
MW_DV_INLINE unsigned MwDvFloor(const MW_DV_STEP *S, unsigned N, unsigned long long Hz)
{
    unsigned best = 0;

    for (unsigned i = 0; i < N; i++)
        if (S[i].Hz <= Hz)
            best = i;
    return best;
}

/* devfreq_recommended_opp: the lowest step at or above Hz, else the top. */
MW_DV_INLINE unsigned MwDvCeil(const MW_DV_STEP *S, unsigned N, unsigned long long Hz)
{
    for (unsigned i = 0; i < N; i++)
        if (S[i].Hz >= Hz)
            return i;
    return N - 1u;
}

/* simple_ondemand with panthor's thresholds. Busy and Total in any one
 * unit (100 ns here); CurHz the clock now. Returns the step to go to. */
MW_DV_INLINE unsigned MwDvOndemand(const MW_DV_STEP *S, unsigned N, unsigned long long Busy,
                                   unsigned long long Total, unsigned long CurHz)
{
    unsigned long long target;

    if (N == 0)
        return 0;
    if (Busy > Total)
        Busy = Total;
    while (Busy >= (1ull << 24) || Total >= (1ull << 24)) {
        Busy >>= 7;
        Total >>= 7;
    }
    if (Total == 0 || Busy * 100 > Total * MW_DV_UPTHRESHOLD || CurHz == 0)
        return N - 1u;
    if (Busy * 100 > Total * (MW_DV_UPTHRESHOLD - MW_DV_DOWNDIFFERENTIAL))
        return MwDvCeil(S, N, CurHz);
    target = Busy * CurHz / Total;
    target = target * 100 / (MW_DV_UPTHRESHOLD - MW_DV_DOWNDIFFERENTIAL / 2);
    return MwDvCeil(S, N, target);
}

/* The temperature cap, one reading a second. */
typedef struct {
    unsigned Cap;               /* highest step allowed */
    unsigned Invalid;           /* readings in a row that were not a temperature */
    unsigned Downs, Ups;        /* steps taken so far */
    long LastMilliC;
} MW_DV_THERM;

MW_DV_INLINE void MwDvThermInit(MW_DV_THERM *T, unsigned N)
{
    T->Cap = N != 0 ? N - 1u : 0;
    T->Invalid = 0;
    T->Downs = T->Ups = 0;
    T->LastMilliC = 0;
}

/* Returns -1 when the cap went one step down, 1 up, 0 unchanged. */
MW_DV_INLINE int MwDvThermStep(MW_DV_THERM *T, unsigned N, int Valid, long MilliC)
{
    int hot;

    if (N == 0)
        return 0;
    if (!Valid) {
        if (T->Invalid < MW_DV_INVALID_LIMIT)
            T->Invalid++;
        if (T->Invalid < MW_DV_INVALID_LIMIT || T->Cap == 0)
            return 0;
        /* The sensor is gone: the lowest step at once, not a step a second. */
        T->Downs += T->Cap;
        T->Cap = 0;
        return -1;
    } else {
        T->Invalid = 0;
        T->LastMilliC = MilliC;
        if (MilliC >= MW_DV_ALERT_MC)
            hot = 1;
        else if (MilliC < MW_DV_ALERT_MC - MW_DV_HYST_MC)
            hot = 0;
        else
            return 0;
    }
    if (hot && T->Cap > 0) {
        T->Cap--;
        T->Downs++;
        return -1;
    }
    if (!hot && T->Cap < N - 1u) {
        T->Cap++;
        T->Ups++;
        return 1;
    }
    return 0;
}

/* The OS cap from the passive-cooling percentage (100 or more: none). */
MW_DV_INLINE unsigned MwDvOsCap(const MW_DV_STEP *S, unsigned N, unsigned long Percent)
{
    if (N == 0)
        return 0;
    if (Percent >= 100)
        return N - 1u;
    return MwDvFloor(S, N, (unsigned long long)S[N - 1u].Hz * Percent / 100u);
}

/* Does a change to ToHz lower the clock CLKSEL158 (Sel) gives? No when the
 * clock is not known: on the PVTPLL (bit 14), or a mux with no rate in Pll.
 * For the drops made for heat, which must never raise the clock. */
MW_DV_INLINE int MwDvLowers(unsigned long Sel, const unsigned long Pll[8], unsigned long ToHz)
{
    if (Sel & (1ul << 14))
        return 0;
    return Pll[(Sel >> 5) & 7u] / ((Sel & 0x1Fu) + 1u) > ToHz;
}

/* Is the trace due, SinceMs after the last one? What rarely changes (a cap,
 * a stop: Dirty) after 5 s; clock switches, which come many times a second
 * under a changing load, after 30 s, and not at all when there were none.
 * Each value written is a flush of the SYSTEM hive. */
#define MW_DV_TRACE_MS          5000u
#define MW_DV_TRACE_SWITCH_MS   30000u
MW_DV_INLINE int MwDvTraceDue(int Dirty, unsigned long Switches, unsigned long Traced, unsigned long long SinceMs)
{
    if (Dirty && SinceMs >= MW_DV_TRACE_MS)
        return 1;
    return Switches != Traced && SinceMs >= MW_DV_TRACE_SWITCH_MS;
}

/* What the clock should be: the governor's step (or, pinned, the stable
 * one, or with no governor the top), under every cap. */
MW_DV_INLINE unsigned MwDvChoose(const MW_DV_STEP *S, unsigned N, unsigned Mode, unsigned Governor,
                                 int Stable, unsigned ThermCap, unsigned OsCap, int Guarded)
{
    unsigned want, cap;

    if (N == 0)
        return 0;
    if (Stable)
        want = MwDvFloor(S, N, MW_DV_UNGUARDED_HZ);
    else if (Mode == MW_DV_MODE_ONDEMAND)
        want = Governor;
    else
        want = N - 1u;
    cap = ThermCap < OsCap ? ThermCap : OsCap;
    if (!Guarded) {
        unsigned g = MwDvFloor(S, N, MW_DV_UNGUARDED_HZ);
        if (g < cap)
            cap = g;
    }
    if (cap > N - 1u)
        cap = N - 1u;
    return want < cap ? want : cap;
}

/* GpuClkR88 at start. Setting: the value as read, MW_DV_SETTING_ABSENT
 * when there is none. TempValid: the GPU's TSADC channel gave a
 * temperature before the MCU boots. Returns the MHz to set, 0 for "leave
 * the firmware's clock"; *NoTemp says the rule held the default back. */
MW_DV_INLINE unsigned long MwR88StartMhz(unsigned long Setting, int TempValid, int *NoTemp)
{
    *NoTemp = 0;
    if (Setting != MW_DV_SETTING_ABSENT)
        return Setting;             /* the user's, even without a sensor */
    if (!TempValid) {
        *NoTemp = 1;
        return 0;
    }
    return MW_DV_START_DEFAULT_MHZ;
}

/* The sensor at run time, for the fixed clock (GpuDvfs 0): once it has
 * read, MW_DV_INVALID_LIMIT unreadable samples in a row ask for the lowest
 * step, once. A sensor that never read asks nothing (the start rule
 * already kept the firmware's clock, or the user set one). */
typedef struct {
    int Seen;                   /* a valid reading so far */
    unsigned Invalid;           /* in a row */
    int Dropped;
} MW_DV_SENSOR;

MW_DV_INLINE int MwDvSensorStep(MW_DV_SENSOR *S, int Valid)
{
    if (Valid) {
        S->Seen = 1;
        S->Invalid = 0;
        return 0;
    }
    if (!S->Seen || S->Dropped)
        return 0;
    if (++S->Invalid < MW_DV_INVALID_LIMIT)
        return 0;
    S->Dropped = 1;
    return 1;
}
