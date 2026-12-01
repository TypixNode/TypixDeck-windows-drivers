// SPDX-License-Identifier: MIT
// Copyright (c) 2026 TypixNode
//
// STC3117 access: READ ONLY. This file never writes a gauge register.
//
// The gauge state is shared with the Linux driver (when the deck boots Linux)
// and with the ESP32-S3 firmware (whenever the I2C mux is on its side). They
// agree through the gauge's battery-backed RAM (0x20..0x2F): byte 10 = 0x5D
// means "seeded for this battery"; whoever finds no mark seeds (writes the
// OCV/SOC tables, CC_CNF/VM_CNF, GG_RST, REG_OCV) and sets it. Windows takes
// no part in that handshake: it only reads the RAM to decide whether REG_SOC
// can be trusted. Writing anything here (even the RAM CRC the Linux driver
// refreshes every poll) could make the other two re-seed and drop the coulomb
// counter.
#include "stc3117batt.h"

// Rest OCV curve of the 604070 4.2 V pack against ST's default (non-uniform)
// SOC breakpoints - the same tables the Linux driver and the ESP firmware load
// into the gauge (stc3117_fuel_gauge.c: ocv_value[] / soc_value[]).
static const USHORT OcvMv[16] = {
    3300, 3450, 3568, 3640, 3680, 3700, 3730, 3750,
    3790, 3820, 3870, 3900, 3940, 4020, 4100, 4200
};
static const USHORT SocX10[16] = {   // tenths of a percent (REG_SOCTAB x 5)
    0, 30, 60, 100, 150, 200, 250, 300,
    400, 500, 600, 650, 700, 800, 900, 1000
};

UCHAR GaugeCrc8(const UCHAR *Data, ULONG Length)
{
    UCHAR crc = 0;
    ULONG i;
    int b;
    for (i = 0; i < Length; ++i) {
        crc ^= Data[i];
        for (b = 0; b < 8; ++b) crc = (UCHAR)((crc & 0x80) ? ((crc << 1) ^ 0x07) : (crc << 1));
    }
    return crc;
}

static NTSTATUS ReadRegs(PDEVICE_CONTEXT Ctx, UCHAR Reg, PUCHAR Buf, ULONG Len)
{
    LARGE_INTEGER t0, t1, f;
    NTSTATUS status;
    t0 = KeQueryPerformanceCounter(&f);
    status = Rp1Transfer(Ctx, STC_I2C_ADDR, &Reg, 1, Buf, Len);
    t1 = KeQueryPerformanceCounter(NULL);
    Ctx->LastXferUs = (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000 / (f.QuadPart ? f.QuadPart : 1));
    if (Ctx->LastXferUs > Ctx->MaxXferUs) Ctx->MaxXferUs = Ctx->LastXferUs;
    return status;
}

static LONG Sext14(ULONG v)
{
    v &= 0x3FFF;
    return v >= 0x2000 ? (LONG)v - 0x4000 : (LONG)v;
}

// One complete reading. Fails (and the caller keeps its previous data) if any
// transfer fails or the chip id is wrong - e.g. while the mux is on the
// ESP32 side, where 0x70 does not answer at all.
NTSTATUS GaugeRead(PDEVICE_CONTEXT Ctx, BT_SAMPLE *S)
{
    UCHAR id = 0, r[16], ram[16];
    NTSTATUS status;
    LONGLONG cur;
    ULONG sense;

    RtlZeroMemory(S, sizeof(*S));
    status = ReadRegs(Ctx, STC_REG_ID, &id, 1);
    if (!NT_SUCCESS(status)) return status;
    S->Id = id;
    if (id != STC_ID) return STATUS_DEVICE_CONFIGURATION_ERROR;

    status = ReadRegs(Ctx, STC_REG_MODE, r, sizeof(r));     // 0x00..0x0F, auto-increment
    if (!NT_SUCCESS(status)) return status;
    status = ReadRegs(Ctx, STC_REG_RAM, ram, sizeof(ram));  // 0x20..0x2F
    if (!NT_SUCCESS(status)) return status;

    S->Mode = r[STC_REG_MODE];
    S->Ctrl = r[STC_REG_CTRL];
    S->RawSoc = (USHORT)(r[STC_REG_SOC] | (r[STC_REG_SOC + 1] << 8));
    S->Counter = (USHORT)(r[STC_REG_COUNTER] | (r[STC_REG_COUNTER + 1] << 8));
    S->RawOcv = (USHORT)(r[STC_REG_OCV] | (r[STC_REG_OCV + 1] << 8));
    S->VoltageMv = ((ULONG)(r[STC_REG_VOLTAGE] | (r[STC_REG_VOLTAGE + 1] << 8)) * 9011u) / 4096u;
    // mA = raw * (24084 / Rsense[mOhm]) / 4096; with Rsense in uOhm:
    //      raw * 24084 * 1000 / Rsense[uOhm] / 4096   (0.588 mA/LSB at 10 mOhm)
    sense = Ctx->Cfg.SenseMicroOhm ? Ctx->Cfg.SenseMicroOhm : 10000;
    cur = (LONGLONG)Sext14(r[STC_REG_CURRENT] | (r[STC_REG_CURRENT + 1] << 8)) * 24084 * 1000 / (LONGLONG)sense / 4096;
    S->CurrentMa = (LONG)cur;
    S->TemperatureC = (LONG)(CHAR)r[STC_REG_TEMPERATURE];

    RtlCopyMemory(S->Ram, ram, sizeof(ram));
    S->RamValid = (USHORT)(ram[0] | (ram[1] << 8)) == STC_RAM_TESTWORD &&
                  GaugeCrc8(ram, STC_RAM_CRC_BYTE) == ram[STC_RAM_CRC_BYTE];
    S->Seeded = S->RamValid && ram[STC_RAM_SEED_BYTE] == STC_RAM_SEED_MARK;
    return STATUS_SUCCESS;
}

// Percent x10 from the terminal voltage, IR-corrected to an open-circuit
// estimate (OCV = V - I*Rint, I positive while charging). This is only an
// estimate: under charge (CV phase) and right after load steps it can be off by
// tens of percent. It is used only while the gauge has not been seeded.
ULONG GaugeEstimatePercentX10(LONG VoltageMv, LONG CurrentMa, ULONG RintMilliOhm)
{
    LONG ocv = VoltageMv - (LONG)(((LONGLONG)CurrentMa * (LONGLONG)RintMilliOhm) / 1000);
    ULONG i;
    if (ocv <= OcvMv[0]) return 0;
    if (ocv >= OcvMv[15]) return 1000;
    for (i = 1; i < 16; ++i) {
        if (ocv <= OcvMv[i]) {
            LONG lo = OcvMv[i - 1], hi = OcvMv[i];
            return SocX10[i - 1] + (ULONG)(((LONG)(SocX10[i] - SocX10[i - 1]) * (ocv - lo)) / (hi - lo));
        }
    }
    return 1000;
}
