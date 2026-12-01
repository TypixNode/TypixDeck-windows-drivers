// SPDX-License-Identifier: MIT
// Bit-banged I2C master on RP1 GPIO10 (SDA) / GPIO11 (SCL), open-drain emulated
// with the RIO output-enable bit (output value is held at 0; "high" = released,
// pulled up by the board).
//
// Coexistence with the Pi5Gpio driver (damian5466 rpi5-windows-drivers rp1-gpio),
// which owns the same register blocks:
//  * Only per-pin registers of GPIO10/11 are written (IO_BANK0 GPIOn_CTRL,
//    PADS_BANK0 GPIOn). Pi5Gpio touches a pin's CTRL/PAD only when a client
//    connects that pin, and nothing in ACPI except the RHPX user-mode proxy
//    references GPIO10/11.
//  * The shared RIO OUT/OE registers are written only through the atomic
//    SET (+0x2000) / CLEAR (+0x3000) aliases with bits 10/11, exactly as
//    Pi5Gpio does, so neither driver can lose the other's bits.
//  * GPIO27 (touch INT) is only read (IO_BANK0 GPIO27_STATUS / CTRL / PAD).
//  * Before claiming, GPIO10/11 must be unconnected (FUNCSEL 5 or 0x1F with
//    OE clear); otherwise the driver refuses (registry ForcePinClaim = 1
//    overrides). The original CTRL/PAD/OUT/OE state is restored on stop.
#include "gt911.h"

#define RP1_IO_BANK0 0x000d0000u
#define RP1_SYS_RIO0 0x000e0000u
#define RP1_PADS_BANK0 0x000f0000u
#define RP1_SET 0x2000u
#define RP1_CLR 0x3000u

#define IO_STATUS(n) (8u * (n))
#define IO_CTRL(n) (4u + 8u * (n))
#define PAD(n) (4u + 4u * (n))
#define RIO_OUT 0x0u
#define RIO_OE 0x4u
#define RIO_IN 0x8u

#define CTRL_FUNCSEL 0x1fu
#define FUNCSEL_SYS_RIO 5u
#define FUNCSEL_NULL 0x1fu
#define PAD_SLEWFAST 0x01u
#define PAD_SCHMITT 0x02u
#define PAD_PDE 0x04u
#define PAD_PUE 0x08u
#define PAD_DRIVE 0x30u
#define PAD_IE 0x40u
#define PAD_OD 0x80u
#define STATUS_INFROMPAD (1u << 17)

#define PIN_SDA 10u
#define PIN_SCL 11u
#define PIN_INT 27u
#define BIT_SDA (1u << PIN_SDA)
#define BIT_SCL (1u << PIN_SCL)

static ULONG Rd(PUCHAR Base, ULONG Offset) { return READ_REGISTER_ULONG((volatile ULONG *)(Base + Offset)); }
static VOID Wr(PUCHAR Base, ULONG Offset, ULONG Value) { WRITE_REGISTER_ULONG((volatile ULONG *)(Base + Offset), Value); }

static PUCHAR MapRegs(PHYSICAL_ADDRESS Base, ULONG Offset, SIZE_T Length)
{
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = Base.QuadPart + Offset;
    return (PUCHAR)MmMapIoSpaceEx(pa, Length, PAGE_READWRITE | PAGE_NOCACHE);
}

// ---------------------------------------------------------------- line level

static ULONG LinesIn(GT_RP1 *r) { return Rd(r->Rio0, RIO_IN); }

// high = release (OE clear), low = drive 0 (OE set). The read flushes the
// posted PCIe write so that the following delay starts after the edge.
static VOID Line(GT_RP1 *r, ULONG Bit, BOOLEAN High)
{
    Wr(r->Rio0, (High ? RP1_CLR : RP1_SET) + RIO_OE, Bit);
    (void)LinesIn(r);
}

typedef struct _BB {
    GT_RP1 *R;
    ULONG Half;
    BOOLEAN Timeout;
} BB;

static VOID Hold(BB *b) { KeStallExecutionProcessor(b->Half); }

static VOID SclHigh(BB *b)
{
    ULONG i;
    Line(b->R, BIT_SCL, TRUE);
    if (b->Timeout) return;   // already failed once in this transfer: do not wait again
    // clock stretching, at most ~2 ms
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

// returns TRUE when the target acknowledged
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

// Free a target that holds SDA low (interrupted transfer): up to 9 clocks, then STOP.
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

NTSTATUS Rp1Open(PDEVICE_CONTEXT Ctx)
{
    GT_RP1 *r = &Ctx->Rp1;
    PUCHAR sysinfo;
    ULONG pins[2] = { PIN_SDA, PIN_SCL };
    ULONG i, out, oe;

    r->Bar1.QuadPart = ((LONGLONG)Ctx->Cfg.Bar1High << 32) | Ctx->Cfg.Bar1Low;
    // The address is RP1 BAR1 as assigned by the firmware; check SYSINFO.CHIP_ID
    // (0x20001927 on C0, 0x10001927 on B0) before writing anything.
    sysinfo = MapRegs(r->Bar1, 0, PAGE_SIZE);
    if (!sysinfo) return STATUS_INSUFFICIENT_RESOURCES;
    r->ChipId = Rd(sysinfo, 0);
    MmUnmapIoSpace(sysinfo, PAGE_SIZE);
    GtDiagULong(Ctx, L"DiagRp1ChipId", r->ChipId);
    if ((r->ChipId & 0x0fffffffu) != 0x00001927u) {
        GtDiagString(Ctx, L"DiagState", L"RP1 CHIP_ID mismatch: wrong Bar1High/Bar1Low, nothing written");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    r->IoBank0 = MapRegs(r->Bar1, RP1_IO_BANK0, PAGE_SIZE);
    r->Rio0 = MapRegs(r->Bar1, RP1_SYS_RIO0, 4 * PAGE_SIZE);
    r->Pads0 = MapRegs(r->Bar1, RP1_PADS_BANK0, PAGE_SIZE);
    if (!r->IoBank0 || !r->Rio0 || !r->Pads0) { Rp1Close(Ctx); return STATUS_INSUFFICIENT_RESOURCES; }
    r->Mapped = TRUE;

    Rp1WritePinDiag(Ctx, L"DiagBoot");

    out = Rd(r->Rio0, RIO_OUT);
    oe = Rd(r->Rio0, RIO_OE);
    for (i = 0; i < 2; ++i) {
        ULONG fs;
        r->SavedCtrl[i] = Rd(r->IoBank0, IO_CTRL(pins[i]));
        r->SavedPad[i] = Rd(r->Pads0, PAD(pins[i]));
        fs = r->SavedCtrl[i] & CTRL_FUNCSEL;
        if (!Ctx->Cfg.ForcePinClaim &&
            ((fs != FUNCSEL_SYS_RIO && fs != FUNCSEL_NULL) ||
             (fs == FUNCSEL_SYS_RIO && (oe & (1u << pins[i]))))) {
            GtDiagString(Ctx, L"DiagState", L"GPIO10/11 in use by another function; not claimed (ForcePinClaim=1 overrides)");
            Rp1Close(Ctx);
            return STATUS_DEVICE_BUSY;
        }
    }
    r->SavedOut = out & (BIT_SDA | BIT_SCL);
    r->SavedOe = oe & (BIT_SDA | BIT_SCL);

    // Released state first, then route the pads to SYS_RIO.
    Wr(r->Rio0, RP1_CLR + RIO_OE, BIT_SDA | BIT_SCL);
    Wr(r->Rio0, RP1_CLR + RIO_OUT, BIT_SDA | BIT_SCL);
    for (i = 0; i < 2; ++i) {
        ULONG pad = r->SavedPad[i];
        pad &= ~(PAD_OD | PAD_PDE | PAD_SLEWFAST);
        pad |= PAD_IE | PAD_PUE | PAD_SCHMITT;   // board has 3V3 pull-ups too
        Wr(r->Pads0, PAD(pins[i]), pad);
        Wr(r->IoBank0, IO_CTRL(pins[i]), FUNCSEL_SYS_RIO);  // no overrides, no IRQ enables
    }
    (void)Rd(r->IoBank0, IO_CTRL(PIN_SCL));
    r->PinsClaimed = TRUE;
    KeStallExecutionProcessor(50);
    Rp1WritePinDiag(Ctx, L"DiagClaimed");
    return STATUS_SUCCESS;
}

VOID Rp1Close(PDEVICE_CONTEXT Ctx)
{
    GT_RP1 *r = &Ctx->Rp1;
    ULONG pins[2] = { PIN_SDA, PIN_SCL };
    ULONG i;
    if (r->PinsClaimed) {
        // release the bus, then restore exactly what was there before
        Wr(r->Rio0, RP1_CLR + RIO_OE, BIT_SDA | BIT_SCL);
        for (i = 0; i < 2; ++i) {
            ULONG bit = 1u << pins[i];
            Wr(r->Rio0, ((r->SavedOut & bit) ? RP1_SET : RP1_CLR) + RIO_OUT, bit);
            Wr(r->IoBank0, IO_CTRL(pins[i]), r->SavedCtrl[i]);
            Wr(r->Rio0, ((r->SavedOe & bit) ? RP1_SET : RP1_CLR) + RIO_OE, bit);
            Wr(r->Pads0, PAD(pins[i]), r->SavedPad[i]);
        }
        (void)Rd(r->Pads0, PAD(PIN_SCL));
        r->PinsClaimed = FALSE;
    }
    if (r->IoBank0) { MmUnmapIoSpace(r->IoBank0, PAGE_SIZE); r->IoBank0 = NULL; }
    if (r->Rio0) { MmUnmapIoSpace(r->Rio0, 4 * PAGE_SIZE); r->Rio0 = NULL; }
    if (r->Pads0) { MmUnmapIoSpace(r->Pads0, PAGE_SIZE); r->Pads0 = NULL; }
    r->Mapped = FALSE;
}

VOID Rp1WritePinDiag(PDEVICE_CONTEXT Ctx, PCWSTR Prefix)
{
    GT_RP1 *r = &Ctx->Rp1;
    static const ULONG pins[3] = { PIN_SDA, PIN_SCL, PIN_INT };
    WCHAR name[64];
    ULONG i;
    if (!r->Mapped && !(r->IoBank0 && r->Rio0 && r->Pads0)) return;
    for (i = 0; i < 3; ++i) {
        RtlStringCchPrintfW(name, 64, L"%sCtrl%u", Prefix, pins[i]);
        GtDiagULong(Ctx, name, Rd(r->IoBank0, IO_CTRL(pins[i])));
        RtlStringCchPrintfW(name, 64, L"%sStatus%u", Prefix, pins[i]);
        GtDiagULong(Ctx, name, Rd(r->IoBank0, IO_STATUS(pins[i])));
        RtlStringCchPrintfW(name, 64, L"%sPad%u", Prefix, pins[i]);
        GtDiagULong(Ctx, name, Rd(r->Pads0, PAD(pins[i])));
    }
    RtlStringCchPrintfW(name, 64, L"%sRioIn", Prefix);
    GtDiagULong(Ctx, name, Rd(r->Rio0, RIO_IN));
    RtlStringCchPrintfW(name, 64, L"%sRioOe", Prefix);
    GtDiagULong(Ctx, name, Rd(r->Rio0, RIO_OE));
    RtlStringCchPrintfW(name, 64, L"%sRioOut", Prefix);
    GtDiagULong(Ctx, name, Rd(r->Rio0, RIO_OUT));
}

static BOOLEAN BusIdle(PDEVICE_CONTEXT Ctx, BB *b)
{
    ULONG in = LinesIn(&Ctx->Rp1);
    if (!(in & BIT_SCL)) return FALSE;          // SCL held low: nothing we can do
    if (!(in & BIT_SDA)) BbRecover(b);
    return (LinesIn(&Ctx->Rp1) & (BIT_SDA | BIT_SCL)) == (BIT_SDA | BIT_SCL);
}

BOOLEAN Rp1Probe(PDEVICE_CONTEXT Ctx, UCHAR Addr)
{
    BB b = { &Ctx->Rp1, Ctx->Cfg.HalfPeriodUs, FALSE };
    BOOLEAN ack;
    if (!Ctx->Rp1.PinsClaimed || !BusIdle(Ctx, &b)) return FALSE;
    BbStart(&b);
    ack = BbWriteByte(&b, (UCHAR)(Addr << 1));
    BbStop(&b);
    return ack && !b.Timeout;
}

NTSTATUS Rp1Transfer(PDEVICE_CONTEXT Ctx, UCHAR Addr, const UCHAR *Write, ULONG WriteLength,
                     PUCHAR Read, ULONG ReadLength)
{
    BB b = { &Ctx->Rp1, Ctx->Cfg.HalfPeriodUs, FALSE };
    ULONG i;
    NTSTATUS status = STATUS_SUCCESS;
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
