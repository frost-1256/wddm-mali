/*
 * usbcport.c - UsbcDp 2 on the RK3588: DisplayPort hot-plug with
 * woa-rockchip's USB-C port driver (rkusbcpd), through the callback
 * object \Callback\RkUsbcPort0 (rk_usbc_port.h, docs/USBC-DP.md).
 *
 * rkusbcpd negotiates PD and the alt mode, sets the USBDP PHY up for the
 * plug and pin assignment and forces HPD high in the VO0 GRF; this file
 * only listens. The callback runs in rkusbcpd's worker thread: it copies
 * the state and wakes nothing; DpPoll (hpd.c) acts on it in the poll
 * thread through MwUsbcPortPoll. Around a PHY set-up (PHY_PREPARE ..
 * PHY_DONE) PhyHeld keeps every PMA access out (dp.c R88Powered), and
 * PHY_PREPARE waits for HwLock so an access in progress ends first.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "maliwddm.h"

static void TakeState(MW_DP *D, const RK_USBC_PORT_STATE *S)
{
    KIRQL irql;

    if (S == NULL || S->Size < sizeof(*S) || S->Version == 0)
        return;
    KeAcquireSpinLock(&D->PortLock, &irql);
    D->Port = *S;
    KeReleaseSpinLock(&D->PortLock, irql);
    InterlockedExchange(&D->PortPending, 1);
}

static VOID PortCallback(PVOID Context, PVOID Code, PVOID Arg)
{
    MW_ADAPTER *A = (MW_ADAPTER *)Context;
    MW_DP *D = &A->Hdmi.Dp;
    LARGE_INTEGER t;
    ULONG_PTR c = (ULONG_PTR)Code;

    /* Counted here, written by the poll thread (Usbc_Cb1..4). */
    InterlockedIncrement(&D->PortCb[c >= 1 && c <= 4 ? c : 0]);
    if (Code == RK_USBC_PORT_STATE_CHANGED) {
        TakeState(D, (const RK_USBC_PORT_STATE *)Arg);
    } else if (Code == RK_USBC_PORT_PHY_PREPARE) {
        RK_USBC_PHY_PREPARE *p = (RK_USBC_PHY_PREPARE *)Arg;
        if (p != NULL)
            InterlockedIncrement(&p->Listeners);
        /* No new PMA access from here; then wait for one in progress. */
        InterlockedExchange(&D->PhyHeld, 1);
        t.QuadPart = -500ll * 10000;
        if (KeWaitForSingleObject(&A->Hdmi.HwLock, Executive, KernelMode, FALSE, &t) == STATUS_SUCCESS) {
            KeReleaseMutex(&A->Hdmi.HwLock, FALSE);
            if (p != NULL)
                InterlockedIncrement(&p->Acks);
        } else {
            /* Busy (a mode set): no ack, rkusbcpd asks again later. */
            InterlockedExchange(&D->PhyHeld, 0);
            D->PhyBusy++;
        }
        D->PhyPrepares++;
    } else if (Code == RK_USBC_PORT_PHY_DONE) {
        InterlockedExchange(&D->PhyHeld, 0);
        TakeState(D, (const RK_USBC_PORT_STATE *)Arg);
    }
}

void MwUsbcPortOpen(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING name;
    RK_USBC_PORT_STATE s;
    NTSTATUS st;

    if (D->PortObj != NULL)
        return;
    KeInitializeSpinLock(&D->PortLock);
    RtlInitUnicodeString(&name, RK_USBC_PORT_CALLBACK_NAME);
    /* OBJ_PERMANENT (rk_usbc_port.h): else the name is gone when
     * ExCreateCallback returns, and each side has an object of its own. */
    InitializeObjectAttributes(&oa, &name, RK_USBC_PORT_OBJ_ATTRIBUTES, NULL, NULL);
    st = ExCreateCallback(&D->PortObj, &oa, TRUE, TRUE);
    MwLog(A, L"Usbc_Open", (ULONG)st);
    if (!NT_SUCCESS(st)) {
        D->PortObj = NULL;
        return;
    }
    D->PortReg = ExRegisterCallback(D->PortObj, PortCallback, A);
    MwLog(A, L"Usbc_Reg", D->PortReg != NULL);
    /* rkusbcpd may have started first. */
    RtlZeroMemory(&s, sizeof(s));
    s.Size = sizeof(s);
    ExNotifyCallback(D->PortObj, RK_USBC_PORT_QUERY, &s);
    MwLog(A, L"Usbc_QueryVersion", s.Version);
    TakeState(D, &s);
}

void MwUsbcPortClose(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;

    if (D->PortReg != NULL) {
        ExUnregisterCallback(D->PortReg);
        D->PortReg = NULL;
    }
    if (D->PortObj != NULL) {
        ObDereferenceObject(D->PortObj);
        D->PortObj = NULL;
    }
    InterlockedExchange(&D->PhyHeld, 0);
}

/*
 * The poll thread, before DpPoll's AUX reading. MW_USBC_GONE: the alt mode
 * is gone (unplugged, or a partner without DP), tell Windows now instead
 * of after two AUX misses. A configured mode on a PHY set up again, or a
 * DP side that was not there at start or at the last try: MwDpStart again
 * (lanes, caps, EDID), at most every poll after an event and every 5 polls
 * otherwise. Trace: Usbc_State (attached | DP << 4 | lanes << 8 | HPD <<
 * 12 | flipped << 16), Usbc_Gen, Usbc_PhyGen, Usbc_Starts, Usbc_StartOk,
 * Usbc_PhyPrepares, Usbc_PhyBusy; Usbc_Cb1..4 (callbacks received per
 * code, Usbc_Cb0 any other) whenever one changes.
 */
ULONG MwUsbcPortPoll(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    RK_USBC_PORT_STATE s;
    BOOLEAN pending, ok, phyNew;
    KIRQL irql;
    static const PCWSTR CbName[5] = { L"Usbc_Cb0", L"Usbc_Cb1", L"Usbc_Cb2", L"Usbc_Cb3", L"Usbc_Cb4" };
    ULONG i;

    if (D->PortObj == NULL)
        return MW_USBC_NONE;
    for (i = 0; i < 5; i++) {
        LONG n = D->PortCb[i];
        if (n != D->PortCbLogged[i]) {
            D->PortCbLogged[i] = n;
            MwLog(A, CbName[i], (ULONG)n);
        }
    }
    pending = InterlockedExchange(&D->PortPending, 0) != 0;
    KeAcquireSpinLock(&D->PortLock, &irql);
    s = D->Port;
    KeReleaseSpinLock(&D->PortLock, irql);
    if (s.Version == 0)
        return MW_USBC_NONE;
    if (pending) {
        MwLog(A, L"Usbc_State", s.Attached | s.DpConfigured << 4 | s.DpLanes << 8 | s.Hpd << 12 | s.Flipped << 16);
        MwLog(A, L"Usbc_Gen", s.Generation);
        MwLog(A, L"Usbc_PhyGen", s.PhyGeneration);
        MwLog(A, L"Usbc_PhyPrepares", D->PhyPrepares);
        MwLog(A, L"Usbc_PhyBusy", D->PhyBusy);
    }
    if (!s.DpConfigured) {
        D->PortPhyGen = s.PhyGeneration;
        return pending ? MW_USBC_GONE : MW_USBC_NONE;
    }
    /* Running: a new PHY set-up waits until Windows has let go of it. */
    if (D->PhyHeld || D->Live)
        return MW_USBC_NONE;
    phyNew = s.PhyGeneration != D->PortPhyGen;
    if (!phyNew && (D->Present || (!pending && ++D->PortRetry % 5 != 0)))
        return MW_USBC_NONE;
    /* Usbc_StartWhy: a new PHY set-up | an event pending << 1 | the
     * every-5-polls retry << 2 | DP was present << 3. */
    MwLog(A, L"Usbc_StartWhy", (phyNew ? 1u : 0) | (pending ? 2u : 0) | (!phyNew && !pending ? 4u : 0) |
                                   (D->Present ? 8u : 0));
    KeWaitForSingleObject(&H->HwLock, Executive, KernelMode, FALSE, NULL);
    ok = FALSE;
    if (!H->Busy && !D->PhyHeld) {
        ok = MwDpStart(A);
        D->PortPhyGen = s.PhyGeneration;
    } else {
        InterlockedExchange(&D->PortPending, 1);
    }
    KeReleaseMutex(&H->HwLock, FALSE);
    MwLog(A, L"Usbc_Starts", ++D->PortStarts);
    MwLog(A, L"Usbc_StartOk", ok);
    return MW_USBC_NONE;
}
