// SPDX-License-Identifier: MIT
// Copyright (c) 2026 TypixNode
//
// Bit-banged I2C master on RP1 GPIO38 (SDA) / GPIO39 (SCL) = the compute
// module's SDA0/SCL0 pins (CM5 datasheet 2.6.1). Same technique as
// touch-gt911/src/rp1i2c.c (open drain emulated with the RIO output-enable
// bit, output value held at 0), moved to RP1 IO bank 2.
//
// On the TypixDeck 0720 carrier this pair carries (netlist
// Netlist_PCB_TypixNode_1_2026-07-20.tel, nets CM_SDA0/CM_SCL0):
//   * the STC3117 fuel gauge U53 at 0x70, behind the TPG4899 mux U71
//     (PI_GAUGE_SDA/SCL); MUX_SEL low (R105 10k pull-down, power-on default)
//     = Pi side, high (ESP32 via AW9523 P0_0) = ESP32 side, gauge invisible here
//   * the EMC2301 fan controller U35 at 0x2F (no Windows driver uses it)
//   * CN9 and the camera connector FPC1
//   Pull-ups: R46/R47 4.7k to GPIO_VREF on the carrier, 1.8k inside the CM5.
//
// Coexistence:
//  * GT911 touch driver: GPIO10/11, IO bank 0 / RIO0 - other register blocks.
//  * Pi5Gpio (rpi5-uefi RP1 GPIO driver) owns IO_BANK2/SYS_RIO2/PADS_BANK2 too.
//    Only the per-pin registers of GPIO38/39 are written, and RIO OUT/OE only
//    through the atomic SET (+0x2000) / CLR (+0x3000) aliases.
//  * RP1 I2C6 (the controller Linux uses on these pins) is declared in the
//    rpi5-uefi DSDT as a plain RPI0005 device without the RPI0050 CID or a
//    PinFunction, so Pi5I2c does not bind to it. Pins left on FUNCSEL 3
//    (i2c6) by firmware are therefore taken (AcceptI2c6Function = 1) and put
//    back on stop.
#include "stc3117batt.h"

#define RP1_IO_BANK2 0x000d8000u
#define RP1_SYS_RIO2 0x000e8000u
#define RP1_PADS_BANK2 0x000f8000u
#define RP1_SET 0x2000u
#define RP1_CLR 0x3000u
#define BANK2_FIRST 34u

#define IO_STATUS(n) (8u * (n))
#define IO_CTRL(n) (4u + 8u * (n))
#define PAD(n) (4u + 4u * (n))
#define RIO_OUT 0x0u
#define RIO_OE 0x4u
#define RIO_IN 0x8u

#define CTRL_FUNCSEL 0x1fu
#define FUNCSEL_I2C6 3u            // pinctrl-rp1.c: PIN(38/39, spi8, uart5, mic, i2c6, aaud, gpio, ...)
#define FUNCSEL_SYS_RIO 5u
#define FUNCSEL_NULL 0x1fu
#define PAD_SLEWFAST 0x01u
#define PAD_SCHMITT 0x02u
#define PAD_PDE 0x04u
#define PAD_PUE 0x08u
#define PAD_IE 0x40u
#define PAD_OD 0x80u

#define PIN_SDA 38u
#define PIN_SCL 39u
#define OFF_SDA (PIN_SDA - BANK2_FIRST)
#define OFF_SCL (PIN_SCL - BANK2_FIRST)
#define BIT_SDA (1u << OFF_SDA)
#define BIT_SCL (1u << OFF_SCL)

static ULONG Rd(PUCHAR Base, ULONG Offset) { return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset)); }
static VOID Wr(PUCHAR Base, ULONG Offset, ULONG Value) { WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Offset), Value); }

static PUCHAR MapRegs(PHYSICAL_ADDRESS Base, ULONG Offset, SIZE_T Length)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = Base.QuadPart + Offset;
    return (PUCHAR)MmMapIoSpaceEx(pa, Length, PAGE_READWRITE | PAGE_NOCACHE);
}

// ---------------------------------------------------------------- line level

static ULONG LinesIn(BT_RP1 *r) { return Rd(r->Rio2, RIO_IN); }

// high = release (OE clear), low = drive 0 (OE set). The read flushes the
// posted PCIe write so that the following delay starts after the edge.
static VOID Line(BT_RP1 *r, ULONG Bit, BOOLEAN High)
{
    Wr(r->Rio2, (High ? RP1_CLR : RP1_SET) + RIO_OE, Bit);
    (void)LinesIn(r);
}

typedef struct _BB {
    BT_RP1 *R;
    ULONG Half;
    BOOLEAN Timeout;
} BB;

static VOID Hold(BB *b) { KeStallExecutionProcessor(b->Half); }

static VOID SclHigh(BB *b)
{
    ULONG i;
    Line(b->R, BIT_SCL, TRUE);
    if (b->Timeout) return;
    // clock stretching (the STC3117 does not stretch; bounded anyway), at most ~2 ms
    for (i = 0; i < 1000 && !(LinesIn(b->R) & BIT_SCL); ++i) KeStallExecutionProcessor(2);
    if (!(LinesIn(b->R) & BIT_SCL)) b->Timeout = TRUE;
}

static VOID BbStart(BB *b)
{
    Line(b->R, BIT_SDA, TRUE);
    SclHigh(b);
    Hold(b);
    Line(b->R, BIT_SDA, FALSE);
    Hold(b);
    Line(b->R, BIT_SCL, FALSE);
    Hold(b);
}

static VOID BbStop(BB *b)
{
    Line(b->R, BIT_SDA, FALSE);
    Hold(b);
    SclHigh(b);
    Hold(b);
    Line(b->R, BIT_SDA, TRUE);
    Hold(b);
}

static BOOLEAN BbWriteByte(BB *b, UCHAR v)
{
    int i;
    BOOLEAN ack;
    for (i = 7; i >= 0; --i) {
        Line(b->R, BIT_SDA, (BOOLEAN)((v >> i) & 1));
        Hold(b);
        SclHigh(b);
        Hold(b);
        Line(b->R, BIT_SCL, FALSE);
    }
    Line(b->R, BIT_SDA, TRUE);
    Hold(b);
    SclHigh(b);
    Hold(b);
    ack = !(LinesIn(b->R) & BIT_SDA);
    Line(b->R, BIT_SCL, FALSE);
    Hold(b);
    return ack;
}

static UCHAR BbReadByte(BB *b, BOOLEAN Last)
{
    int i;
    UCHAR v = 0;
    Line(b->R, BIT_SDA, TRUE);
    for (i = 0; i < 8; ++i) {
        Hold(b);
        SclHigh(b);
        Hold(b);
        v = (UCHAR)((v << 1) | ((LinesIn(b->R) & BIT_SDA) ? 1 : 0));
        Line(b->R, BIT_SCL, FALSE);
    }
    Line(b->R, BIT_SDA, Last);   // ACK = drive low, NACK = release
    Hold(b);
    SclHigh(b);
    Hold(b);
    Line(b->R, BIT_SCL, FALSE);
    Line(b->R, BIT_SDA, TRUE);
    Hold(b);
    return v;
}

// Free a target that holds SDA low (e.g. the mux switched in the middle of a
// transfer): up to 9 clocks, then STOP.
static VOID BbRecover(BB *b)
{
    int i;
    Line(b->R, BIT_SDA, TRUE);
    for (i = 0; i < 9 && !(LinesIn(b->R) & BIT_SDA); ++i) {
        Line(b->R, BIT_SCL, FALSE);
        Hold(b);
        SclHigh(b);
        Hold(b);
    }
    BbStop(b);
}

// ---------------------------------------------------------------- public

static BOOLEAN PinFree(const BT_CONFIG *Cfg, ULONG Ctrl, ULONG Oe, ULONG Bit)
{
    ULONG fs = Ctrl & CTRL_FUNCSEL;
    if (Cfg->ForcePinClaim) return TRUE;
    if (fs == FUNCSEL_NULL) return TRUE;
    if (fs == FUNCSEL_SYS_RIO) return !(Oe & Bit);   // RIO, nobody driving it
    if (fs == FUNCSEL_I2C6) return Cfg->AcceptI2c6Function != 0;
    return FALSE;
}

NTSTATUS Rp1Open(PDEVICE_CONTEXT Ctx)
{
    BT_RP1 *r = &Ctx->Rp1;
    PUCHAR sysinfo;
    ULONG offs[2] = { OFF_SDA, OFF_SCL };
    ULONG i, out, oe;

    r->Bar1.QuadPart = ((LONGLONG)Ctx->Cfg.Bar1High << 32) | Ctx->Cfg.Bar1Low;
    // RP1 BAR1 as assigned by the firmware; check SYSINFO.CHIP_ID before
    // writing anything (0x20001927 on C0, 0x10001927 on B0).
    sysinfo = MapRegs(r->Bar1, 0, PAGE_SIZE);
    if (!sysinfo) return STATUS_INSUFFICIENT_RESOURCES;
    r->ChipId = Rd(sysinfo, 0);
    MmUnmapIoSpace(sysinfo, PAGE_SIZE);
    BtDiagULong(L"DiagRp1ChipId", r->ChipId);
    if ((r->ChipId & 0x0fffffffu) != 0x00001927u) {
        BtDiagString(L"DiagState", L"RP1 CHIP_ID mismatch: wrong Rp1Bar1High/Rp1Bar1Low, nothing written");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    r->IoBank2 = MapRegs(r->Bar1, RP1_IO_BANK2, PAGE_SIZE);
    r->Rio2 = MapRegs(r->Bar1, RP1_SYS_RIO2, 4 * PAGE_SIZE);
    r->Pads2 = MapRegs(r->Bar1, RP1_PADS_BANK2, PAGE_SIZE);
    if (!r->IoBank2 || !r->Rio2 || !r->Pads2) { Rp1Close(Ctx); return STATUS_INSUFFICIENT_RESOURCES; }
    r->Mapped = TRUE;

    Rp1WritePinDiag(Ctx, L"DiagBoot");
    if (Ctx->Cfg.ProbeOnly) {
        BtDiagString(L"DiagState", L"probe only (ProbeOnly=1): GPIO38/39 state in DiagBoot*, nothing claimed or written");
        Rp1Close(Ctx);
        return STATUS_DEVICE_BUSY;
    }

    out = Rd(r->Rio2, RIO_OUT);
    oe = Rd(r->Rio2, RIO_OE);
    for (i = 0; i < 2; ++i) {
        r->SavedCtrl[i] = Rd(r->IoBank2, IO_CTRL(offs[i]));
        r->SavedPad[i] = Rd(r->Pads2, PAD(offs[i]));
        if (!PinFree(&Ctx->Cfg, r->SavedCtrl[i], oe, 1u << offs[i])) {
            BtDiagString(L"DiagState", L"GPIO38/39 in use by another function; not claimed (ForcePinClaim=1 overrides)");
            Rp1Close(Ctx);
            return STATUS_DEVICE_BUSY;
        }
    }
    r->SavedOut = out & (BIT_SDA | BIT_SCL);
    r->SavedOe = oe & (BIT_SDA | BIT_SCL);

    // Released state first, then route the pads to SYS_RIO.
    Wr(r->Rio2, RP1_CLR + RIO_OE, BIT_SDA | BIT_SCL);
    Wr(r->Rio2, RP1_CLR + RIO_OUT, BIT_SDA | BIT_SCL);
    for (i = 0; i < 2; ++i) {
        ULONG pad = r->SavedPad[i];
        pad &= ~(PAD_OD | PAD_PDE | PAD_SLEWFAST);
        pad |= PAD_IE | PAD_PUE | PAD_SCHMITT;   // board and module have pull-ups too
        Wr(r->Pads2, PAD(offs[i]), pad);
        Wr(r->IoBank2, IO_CTRL(offs[i]), FUNCSEL_SYS_RIO);  // no overrides, no IRQ enables
    }
    (void)Rd(r->IoBank2, IO_CTRL(OFF_SCL));
    r->PinsClaimed = TRUE;
    KeStallExecutionProcessor(50);
    Rp1WritePinDiag(Ctx, L"DiagClaimed");
    return STATUS_SUCCESS;
}

VOID Rp1Close(PDEVICE_CONTEXT Ctx)
{
    BT_RP1 *r = &Ctx->Rp1;
    ULONG offs[2] = { OFF_SDA, OFF_SCL };
    ULONG i;
    if (r->PinsClaimed) {
        Wr(r->Rio2, RP1_CLR + RIO_OE, BIT_SDA | BIT_SCL);
        for (i = 0; i < 2; ++i) {
            ULONG bit = 1u << offs[i];
            Wr(r->Rio2, ((r->SavedOut & bit) ? RP1_SET : RP1_CLR) + RIO_OUT, bit);
            Wr(r->IoBank2, IO_CTRL(offs[i]), r->SavedCtrl[i]);
            Wr(r->Rio2, ((r->SavedOe & bit) ? RP1_SET : RP1_CLR) + RIO_OE, bit);
            Wr(r->Pads2, PAD(offs[i]), r->SavedPad[i]);
        }
        (void)Rd(r->Pads2, PAD(OFF_SCL));
        r->PinsClaimed = FALSE;
    }
    if (r->IoBank2) { MmUnmapIoSpace(r->IoBank2, PAGE_SIZE); r->IoBank2 = NULL; }
    if (r->Rio2) { MmUnmapIoSpace(r->Rio2, 4 * PAGE_SIZE); r->Rio2 = NULL; }
    if (r->Pads2) { MmUnmapIoSpace(r->Pads2, PAGE_SIZE); r->Pads2 = NULL; }
    r->Mapped = FALSE;
}

VOID Rp1WritePinDiag(PDEVICE_CONTEXT Ctx, PCWSTR Prefix)
{
    BT_RP1 *r = &Ctx->Rp1;
    static const ULONG pins[2] = { PIN_SDA, PIN_SCL };
    WCHAR name[64];
    ULONG i;
    if (!(r->IoBank2 && r->Rio2 && r->Pads2)) return;
    for (i = 0; i < 2; ++i) {
        ULONG o = pins[i] - BANK2_FIRST;
        RtlStringCchPrintfW(name, 64, L"%sCtrl%u", Prefix, pins[i]);
        BtDiagULong(name, Rd(r->IoBank2, IO_CTRL(o)));
        RtlStringCchPrintfW(name, 64, L"%sStatus%u", Prefix, pins[i]);
        BtDiagULong(name, Rd(r->IoBank2, IO_STATUS(o)));
        RtlStringCchPrintfW(name, 64, L"%sPad%u", Prefix, pins[i]);
        BtDiagULong(name, Rd(r->Pads2, PAD(o)));
    }
    RtlStringCchPrintfW(name, 64, L"%sRioIn", Prefix);
    BtDiagULong(name, Rd(r->Rio2, RIO_IN));
    RtlStringCchPrintfW(name, 64, L"%sRioOe", Prefix);
    BtDiagULong(name, Rd(r->Rio2, RIO_OE));
}

static BOOLEAN BusIdle(PDEVICE_CONTEXT Ctx, BB *b)
{
    ULONG in = LinesIn(&Ctx->Rp1);
    if (!(in & BIT_SCL)) return FALSE;          // SCL held low: nothing we can do
    if (!(in & BIT_SDA)) BbRecover(b);
    return (LinesIn(&Ctx->Rp1) & (BIT_SDA | BIT_SCL)) == (BIT_SDA | BIT_SCL);
}

// Write (register pointer) then read with a repeated start. This driver only
// ever passes WriteLength = 1 (a register address); it never writes data to
// the gauge.
NTSTATUS Rp1Transfer(PDEVICE_CONTEXT Ctx, UCHAR Addr, const UCHAR *Write, ULONG WriteLength,
                     PUCHAR Read, ULONG ReadLength)
{
    BB b;
    ULONG i;
    NTSTATUS status = STATUS_SUCCESS;
    b.R = &Ctx->Rp1;
    b.Half = Ctx->Cfg.HalfPeriodUs;
    b.Timeout = FALSE;
    if (!Ctx->Rp1.PinsClaimed) return STATUS_DEVICE_NOT_READY;
    if (!BusIdle(Ctx, &b)) return STATUS_DEVICE_BUSY;

    BbStart(&b);
    if (WriteLength) {
        if (!BbWriteByte(&b, (UCHAR)(Addr << 1))) { status = STATUS_NO_SUCH_DEVICE; goto stop; }
        for (i = 0; i < WriteLength; ++i)
            if (!BbWriteByte(&b, Write[i])) { status = STATUS_DEVICE_DATA_ERROR; goto stop; }
        if (ReadLength) {
            // repeated start
            Line(b.R, BIT_SDA, TRUE);
            Hold(&b);
            SclHigh(&b);
            Hold(&b);
            Line(b.R, BIT_SDA, FALSE);
            Hold(&b);
            Line(b.R, BIT_SCL, FALSE);
            Hold(&b);
        }
    }
    if (ReadLength) {
        if (!BbWriteByte(&b, (UCHAR)((Addr << 1) | 1))) { status = STATUS_NO_SUCH_DEVICE; goto stop; }
        for (i = 0; i < ReadLength; ++i) Read[i] = BbReadByte(&b, i + 1 == ReadLength);
    }
stop:
    BbStop(&b);
    if (NT_SUCCESS(status) && b.Timeout) status = STATUS_IO_TIMEOUT;
    return status;
}
