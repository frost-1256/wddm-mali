// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/r88dvfs_calc.h: the RK3588's GPU clock steps (GPLL and
 * CPLL divisions the rail covers, mainline rk3588-opp.dtsi), the load
 * governor (simple_ondemand with panthor_devfreq.c's thresholds), the
 * temperature cap (gpu-alert 85 C, 2 C hysteresis, one step a reading),
 * Windows' passive-cooling cap and stable power; and that every switch
 * between two steps, written as gpuclk_calc.h orders it, never passes a
 * rate above the faster end.
 */
#include <stdio.h>
#include "../../drivers/maliwddm/gpuclk_calc.h"
#include "../../drivers/maliwddm/r88dvfs_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

#define GPLL 1188000000ul
#define CPLL 1500000000ul

static MW_DV_STEP s[MW_DV_MAX_STEPS];

static unsigned board(void)
{
    return MwDvBuildSteps(GPLL, CPLL, 750000000ul, MW_DV_FW_RAIL_UV, s);
}

static void volts(void)
{
    CHECK(MwDvRequiredUv(198000000ul) == 675000, "198 MHz needs mainline's 300 MHz point, 675 mV");
    CHECK(MwDvRequiredUv(594000000ul) == 675000, "594 at 675 mV");
    CHECK(MwDvRequiredUv(600000000ul) == 675000, "600 at 675 mV");
    CHECK(MwDvRequiredUv(700000000ul) == 700000, "700 at 700 mV");
    CHECK(MwDvRequiredUv(750000000ul) == 750000, "750 needs the 800 MHz point, 750 mV");
    CHECK(MwDvRequiredUv(1000000000ul) == 850000, "1 GHz at 850 mV");
    CHECK(MwDvRequiredUv(1188000000ul) == 0, "nothing above 1 GHz");
}

static void steps(void)
{
    static const unsigned long mhz[] = { 198, 297, 396, 594, 750 };
    unsigned n = board();

    CHECK(n == 5, "the 4M: five steps, got %u", n);
    for (unsigned i = 0; i < n && i < 5; i++)
        CHECK((s[i].Hz + 500000) / 1000000 == mhz[i], "step %u is %lu MHz, got %lu", i, mhz[i], s[i].Hz);
    CHECK(s[4].Sel == MwClkVal(1, 2), "750 is CPLL / 2");
    CHECK(s[3].Sel == MwClkVal(0, 2), "594 is GPLL / 2");
    CHECK(s[0].Sel == MwClkVal(0, 6), "198 is GPLL / 6");
    for (unsigned i = 1; i < n; i++)
        CHECK(s[i].Hz > s[i - 1].Hz, "ascending at %u", i);
    for (unsigned i = 0; i < n; i++)
        CHECK(MwDvRequiredUv(s[i].Hz) <= MW_DV_FW_RAIL_UV, "step %u within the firmware's rail", i);

    n = MwDvBuildSteps(GPLL, CPLL, 750000000ul, 700000ul, s);
    CHECK(n == 4 && s[n - 1].Hz == 594000000ul, "at 700 mV no 750 MHz (n %u)", n);
    n = MwDvBuildSteps(GPLL, CPLL, 594000000ul, MW_DV_FW_RAIL_UV, s);
    CHECK(n == 4 && s[n - 1].Hz == 594000000ul, "GpuClkR88 594: top 594 (n %u)", n);
    n = MwDvBuildSteps(GPLL, CPLL, 400000000ul, MW_DV_FW_RAIL_UV, s);
    CHECK(n == 3 && s[n - 1].Hz == 396000000ul, "GpuClkR88 400: top 396 (n %u)", n);
    n = MwDvBuildSteps(GPLL, 0, 750000000ul, MW_DV_FW_RAIL_UV, s);
    CHECK(n == 4, "CPLL unknown: GPLL steps only (n %u)", n);
    n = MwDvBuildSteps(0, CPLL, 750000000ul, MW_DV_FW_RAIL_UV, s);
    CHECK(n == 0, "GPLL unknown: no steps, nothing switched (n %u)", n);
    n = MwDvBuildSteps(GPLL, CPLL, 100000000ul, MW_DV_FW_RAIL_UV, s);
    CHECK(n == 0, "a top below 198: no steps (n %u)", n);
    n = MwDvBuildSteps(GPLL, CPLL, 750000000ul, 600000ul, s);
    CHECK(n == 0, "a rail below every point: no steps (n %u)", n);
    CHECK(MwDvFindSel(s, 0, 0) == -1, "nothing found in no steps");
    n = board();
    CHECK(MwDvFindSel(s, n, 0x4000u | MwClkVal(0, 2)) == -1 || MwDvFindSel(s, n, MwClkVal(0, 2)) == 3,
          "Sel's low byte only");
    CHECK(MwDvFindSel(s, n, MwClkVal(2, 2)) == -1, "AUPLL / 2 is no step");
}

/* No state on the way between any two steps above the faster end. */
static void switches(void)
{
    unsigned long pll[8] = { GPLL, CPLL, 0, 0, 0, 0, 0, 0 };
    unsigned n = board();

    for (unsigned a = 0; a < n; a++)
        for (unsigned b = 0; b < n; b++) {
            unsigned long w[2], reg = s[a].Sel, hi = s[a].Hz > s[b].Hz ? s[a].Hz : s[b].Hz;
            unsigned k = MwClkSteps(s[a].Sel, s[b].Sel, pll, w);

            for (unsigned i = 0; i < k; i++) {
                reg = MwClkApplyWrite(reg, w[i]) & 0xFFu;
                CHECK(MwClkRate(reg, pll) <= hi, "%lu -> %lu passes %lu", s[a].Hz, s[b].Hz, MwClkRate(reg, pll));
                CHECK(((w[i] >> 16) & 0x4000u) == 0, "the PVTPLL bit is never written");
            }
            CHECK(reg == s[b].Sel, "%lu -> %lu ends at the target", s[a].Hz, s[b].Hz);
            CHECK((a == b) == (k == 0), "no write for no change");
        }
}

static void governor(void)
{
    unsigned n = board();

    CHECK(MwDvOndemand(s, n, 0, 0, s[0].Hz) == n - 1, "no time: the top (devfreq)");
    CHECK(MwDvOndemand(s, n, 46, 100, s[0].Hz) == n - 1, "46%% busy: the top");
    CHECK(MwDvOndemand(s, n, 100, 100, s[2].Hz) == n - 1, "all busy: the top");
    CHECK(MwDvOndemand(s, n, 30, 100, 0) == n - 1, "unknown clock: the top");
    CHECK(MwDvOndemand(s, n, 42, 100, s[2].Hz) == 2, "41..45%%: stay");
    CHECK(MwDvOndemand(s, n, 0, 100, s[4].Hz) == 0, "idle: the bottom");
    /* 20% of 750 = 150 MHz of work, / 0.43 = 349 MHz: 396. */
    CHECK(MwDvOndemand(s, n, 20, 100, s[4].Hz) == 2, "20%% at 750: 396, got %u", MwDvOndemand(s, n, 20, 100, s[4].Hz));
    /* 30% of 594 / 0.43 = 414: 594 (the step above 396). */
    CHECK(MwDvOndemand(s, n, 30, 100, s[3].Hz) == 3, "30%% at 594: 594");
    /* 10% of 297 / 0.43 = 69: the bottom. */
    CHECK(MwDvOndemand(s, n, 10, 100, s[1].Hz) == 0, "10%% at 297: 198");
    /* Big numbers (100 ns over 50 ms is 500000): scaled, same answer. */
    CHECK(MwDvOndemand(s, n, 100000, 500000, s[4].Hz) == MwDvOndemand(s, n, 20, 100, s[4].Hz), "scaled");
    CHECK(MwDvOndemand(s, n, 600000000ull, 500000000ull, s[0].Hz) == n - 1, "busy above total clamps");
    CHECK(MwDvOndemand(s, 0, 1, 2, 3) == 0, "no steps");
}

static void thermal(void)
{
    MW_DV_THERM t;
    unsigned n = board();

    MwDvThermInit(&t, n);
    CHECK(t.Cap == n - 1, "starts uncapped");
    CHECK(MwDvThermStep(&t, n, 1, 60000) == 0 && t.Cap == n - 1, "cool: no change");
    CHECK(MwDvThermStep(&t, n, 1, 85000) == -1 && t.Cap == n - 2, "85 C: one step down");
    CHECK(MwDvThermStep(&t, n, 1, 86000) == -1 && t.Cap == n - 3, "still hot: one more");
    CHECK(MwDvThermStep(&t, n, 1, 84000) == 0 && t.Cap == n - 3, "84 C: inside the hysteresis, held");
    CHECK(MwDvThermStep(&t, n, 1, 83000) == 0 && t.Cap == n - 3, "83.0 C: still held");
    CHECK(MwDvThermStep(&t, n, 1, 82999) == 1 && t.Cap == n - 2, "below 83 C: one step up");
    CHECK(MwDvThermStep(&t, n, 1, 70000) == 1 && t.Cap == n - 1, "cool: back to the top");
    CHECK(MwDvThermStep(&t, n, 1, 70000) == 0 && t.Cap == n - 1, "never above the top");
    for (int i = 0; i < 10; i++)
        (void)MwDvThermStep(&t, n, 1, 100000);
    CHECK(t.Cap == 0, "very hot: the bottom, not below");
    MwDvThermInit(&t, n);
    CHECK(MwDvThermStep(&t, n, 0, 0) == 0 && MwDvThermStep(&t, n, 0, 0) == 0, "two bad readings: nothing yet");
    CHECK(MwDvThermStep(&t, n, 0, 0) == -1 && t.Cap == 0, "the third: the lowest step at once");
    CHECK(MwDvThermStep(&t, n, 0, 0) == 0 && t.Cap == 0, "and it stays there");
    CHECK(MwDvThermStep(&t, n, 1, 60000) == 1 && t.Invalid == 0 && t.Cap == 1, "a good cool reading: one step up");
    CHECK(MwDvThermStep(&t, 0, 1, 100000) == 0, "no steps");
}

static void caps(void)
{
    unsigned n = board();

    CHECK(MwDvOsCap(s, n, 100) == n - 1, "100%%: no cap");
    CHECK(MwDvOsCap(s, n, 250) == n - 1, "above 100%%: no cap");
    CHECK(MwDvOsCap(s, n, 80) == 3, "80%% of 750 = 600: 594");
    CHECK(MwDvOsCap(s, n, 79) == 2, "79%% = 592.5: 396 (rounded down)");
    CHECK(MwDvOsCap(s, n, 40) == 1, "40%% = 300: 297");
    CHECK(MwDvOsCap(s, n, 10) == 0, "10%%: the bottom");
    CHECK(MwDvOsCap(s, n, 0) == 0, "0%%: the bottom, never off");

    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 1, 0, n - 1, n - 1, 1) == 1, "the governor's step, uncapped");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 4, 0, 2, n - 1, 1) == 2, "the temperature caps it");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 4, 0, n - 1, 1, 1) == 1, "the OS caps it");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 4, 0, 3, 2, 1) == 2, "the lower cap wins");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 0, 0, 2, 3, 1) == 0, "a cap is never a target");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_CAPS, 0, 0, n - 1, n - 1, 1) == n - 1, "caps only: the top");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_CAPS, 0, 0, 2, n - 1, 1) == 2, "caps only: under the temperature cap");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 4, 0, n - 1, n - 1, 0) == 3, "no TSADC: at most 594");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 0, 1, n - 1, n - 1, 1) == 3, "stable power: 594 whatever the load");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 4, 1, 1, n - 1, 1) == 1, "stable power under a cap");
    CHECK(MwDvChoose(s, n, MW_DV_MODE_ONDEMAND, 4, 0, 9, 9, 1) == n - 1, "a cap past the table is the top");
    CHECK(MwDvChoose(s, 0, MW_DV_MODE_ONDEMAND, 0, 0, 0, 0, 1) == 0, "no steps");
}

/* No temperature, no clock (the RK3588's hard rule). */
static void notemp(void)
{
    MW_DV_SENSOR se = { 0, 0, 0 };
    int nt = -1;

    CHECK(MwR88StartMhz(MW_DV_SETTING_ABSENT, 1, &nt) == 750 && nt == 0, "a sensor, no setting: 750");
    CHECK(MwR88StartMhz(MW_DV_SETTING_ABSENT, 0, &nt) == 0 && nt == 1, "no sensor, no setting: the firmware's clock");
    CHECK(MwR88StartMhz(594, 0, &nt) == 594 && nt == 0, "no sensor, GpuClkR88 594 set: the user's");
    CHECK(MwR88StartMhz(750, 0, &nt) == 750 && nt == 0, "no sensor, GpuClkR88 750 set: the user's");
    CHECK(MwR88StartMhz(0, 1, &nt) == 0 && nt == 0, "GpuClkR88 0: the firmware's, by the setting");
    CHECK(MwR88StartMhz(500, 1, &nt) == 500, "a set value with a sensor");

    for (int i = 0; i < 10; i++)
        CHECK(MwDvSensorStep(&se, 0) == 0, "a sensor that never read asks nothing (%d)", i);
    CHECK(MwDvSensorStep(&se, 1) == 0 && se.Seen, "it reads");
    CHECK(MwDvSensorStep(&se, 0) == 0 && MwDvSensorStep(&se, 0) == 0, "two bad: not yet");
    CHECK(MwDvSensorStep(&se, 1) == 0 && se.Invalid == 0, "a good one starts over");
    CHECK(MwDvSensorStep(&se, 0) == 0 && MwDvSensorStep(&se, 0) == 0, "two bad again");
    CHECK(MwDvSensorStep(&se, 0) == 1, "the third in a row: drop to the lowest step");
    CHECK(MwDvSensorStep(&se, 0) == 0, "once only");
    CHECK(MwDvSensorStep(&se, 1) == 0 && MwDvSensorStep(&se, 0) == 0 && MwDvSensorStep(&se, 0) == 0 &&
          MwDvSensorStep(&se, 0) == 0, "after the drop, never again this start");
}

/* A drop for heat never raises the clock. */
static void lowers(void)
{
    unsigned long pll[8] = { GPLL, CPLL };

    CHECK(MwDvLowers(MwClkVal(1, 2), pll, 594000000ul), "750 to 594 lowers");
    CHECK(!MwDvLowers(MwClkVal(0, 2), pll, 594000000ul), "594 to 594 does not");
    CHECK(!MwDvLowers(MwClkVal(0, 6), pll, 594000000ul), "198 to 594 would raise it");
    CHECK(MwDvLowers(MwClkVal(0, 3), pll, GPLL / 6) && !MwDvLowers(MwClkVal(0, 12), pll, GPLL / 6),
          "the lowest step from 396, not from 99");
    CHECK(!MwDvLowers(MwClkVal(1, 2) | 1u << 14, pll, 594000000ul), "the PVTPLL's rate is not known");
    CHECK(!MwDvLowers(MwClkVal(4, 1), pll, 594000000ul), "nor SPLL's");
}

static void trace(void)
{
    CHECK(!MwDvTraceDue(0, 0, 0, 60000), "nothing happened: no trace");
    CHECK(!MwDvTraceDue(0, 7, 7, 60000), "no switch since the last trace: none, however long ago");
    CHECK(!MwDvTraceDue(0, 8, 7, 5000) && MwDvTraceDue(0, 8, 7, 30000), "switches alone: every 30 s");
    CHECK(!MwDvTraceDue(1, 7, 7, 4999) && MwDvTraceDue(1, 7, 7, 5000), "a cap that moved: after 5 s");
}

int main(void)
{
    lowers();
    trace();
    notemp();
    volts();
    steps();
    switches();
    governor();
    thermal();
    caps();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
