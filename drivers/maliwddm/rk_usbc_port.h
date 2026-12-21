/*
 * rk_usbc_port.h - what rkusbcpd (the USB-C port driver) tells a display
 * driver (maliwddm) about the port, through the named callback object
 * \Callback\RkUsbcPort0. A copy of woa-rockchip
 * drivers/include/rk_usbc_port.h (rkusbcpd); keep the two identical.
 *
 * Both sides open it with ExCreateCallback(Create TRUE, AllowMultiple
 * TRUE) and RK_USBC_PORT_OBJ_ATTRIBUTES. OBJ_PERMANENT is what makes it
 * one object: ExCreateCallback closes its handle before it returns, and a
 * temporary object leaves the namespace with its last handle, so without
 * it the name is gone at once and the other side creates an object of its
 * own (STATUS_SUCCESS on both, nothing ever arrives). rkusbcpd calls ExNotifyCallback(Obj, Code, Arg2) from its worker
 * thread at PASSIVE_LEVEL; a display driver registers with
 * ExRegisterCallback and calls ExNotifyCallback only with
 * RK_USBC_PORT_QUERY. Arg1 is the code:
 *
 *   STATE_CHANGED  Arg2: const RK_USBC_PORT_STATE *. Attach, detach, the
 *                  partner's HPD or an IRQ_HPD. Copy it; act later, in
 *                  your own thread.
 *   PHY_PREPARE    Arg2: RK_USBC_PHY_PREPARE *. The PHY is about to be
 *                  reset and set up again: InterlockedIncrement Listeners,
 *                  and once nothing of yours touches the PMA (an access in
 *                  progress has ended) Acks too, and return. No PMA access
 *                  until PHY_DONE. Fewer Acks than Listeners: rkusbcpd
 *                  sends PHY_DONE without touching the PHY and asks again
 *                  later.
 *   PHY_DONE       Arg2: const RK_USBC_PORT_STATE *. The PHY carries the
 *                  new mapping, DP lanes enabled when DpConfigured, the VO0
 *                  GRF lane select and AUX polarity written. Restart DP
 *                  (lanes, link) if DpConfigured.
 *   QUERY          Arg2: RK_USBC_PORT_STATE * with Size set by the caller;
 *                  rkusbcpd fills it (Version != 0) if it runs.
 *
 * rkusbcpd owns the PHY lane mapping and the VO0_GRF_CON0 HPD bits: HPD is
 * forced high while DisplayPort is configured, low otherwise. The display
 * driver trusts AUX as before.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#define RK_USBC_PORT_CALLBACK_NAME  L"\\Callback\\RkUsbcPort0"
#define RK_USBC_PORT_VERSION        1
#define RK_USBC_PORT_OBJ_ATTRIBUTES (OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_PERMANENT)

#define RK_USBC_PORT_STATE_CHANGED  ((PVOID)(ULONG_PTR)1)
#define RK_USBC_PORT_PHY_PREPARE    ((PVOID)(ULONG_PTR)2)
#define RK_USBC_PORT_PHY_DONE       ((PVOID)(ULONG_PTR)3)
#define RK_USBC_PORT_QUERY          ((PVOID)(ULONG_PTR)4)

#define RK_USBC_ATTACHED_NONE       0
#define RK_USBC_ATTACHED_SINK       1   /* we power it: a USB device, a DP adapter, a dock */
#define RK_USBC_ATTACHED_SOURCE     2   /* a charger or a PC */

typedef struct _RK_USBC_PORT_STATE {
    ULONG Size;             /* sizeof(RK_USBC_PORT_STATE) */
    ULONG Version;          /* RK_USBC_PORT_VERSION; 0: nobody answered */
    ULONG Generation;       /* +1 on every change */
    ULONG PhyGeneration;    /* +1 on every PHY set-up */
    ULONG Attached;         /* RK_USBC_ATTACHED_* */
    ULONG Flipped;          /* plug on CC2 */
    ULONG DpConfigured;     /* DisplayPort Alt Mode entered and configured */
    ULONG DpLanes;          /* 2 (pin D, USB3 beside) or 4 (pin C/E), 0 */
    ULONG Pin;              /* 'C', 'D', 'E' or 0 */
    ULONG Hpd;              /* the partner's HPD (DP Status / Attention) */
    ULONG IrqHpds;          /* IRQ_HPD Attentions so far */
    ULONG Usb3;             /* USB3 on the other two pairs */
} RK_USBC_PORT_STATE;

typedef struct _RK_USBC_PHY_PREPARE {
    RK_USBC_PORT_STATE State;   /* the state the new mapping is for */
    volatile LONG Listeners;    /* display drivers that heard it */
    volatile LONG Acks;         /* ... and stopped PMA access */
} RK_USBC_PHY_PREPARE;
