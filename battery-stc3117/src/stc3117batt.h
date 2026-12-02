// SPDX-License-Identifier: MIT
// Copyright (c) 2026 TypixNode
//
// STC3117 fuel gauge -> Windows battery (KMDF battery miniport on battc.sys).
//
// The battery-class plumbing (WDM IRP preprocessing for IRP_MJ_DEVICE_CONTROL
// and IRP_MJ_SYSTEM_CONTROL, BatteryClassInitializeDevice in
// SelfManagedIoInit, the WMI registration) follows the structure of
// Microsoft's "simbatt" sample (github.com/microsoft/Windows-driver-samples,
// simbatt/func, Ms-PL). No sample code is copied; this file set is original
// and MIT licensed.
#pragma once

#include <ntddk.h>
#include <wdf.h>
#include <wmistr.h>
#include <wmilib.h>
#include <batclass.h>
#include <ntstrsafe.h>

#define BT_POOL_TAG 'B71S'

// ------------------------------------------------------------- STC3117 regs
// Register map and conversions as used by the TypixDeck Linux driver
// (linux/stc3117-fuel-gauge in the TypixDeck repository, itself the mainline
// v6.18 driver with the fixes listed in its README).
#define STC_I2C_ADDR 0x70
#define STC_REG_MODE 0x00          // bit0 VMODE, bit4 GG_RUN
#define STC_REG_CTRL 0x01          // bit3 BATFAIL, bit4 PORDET
#define STC_REG_SOC 0x02           // 16 bit LE, 1/512 %
#define STC_REG_COUNTER 0x04       // conversion counter, 16 bit LE
#define STC_REG_CURRENT 0x06       // 14-bit two's complement, + = charging
#define STC_REG_VOLTAGE 0x08       // 16 bit LE, 2.2 mV/LSB (9011/4096)
#define STC_REG_TEMPERATURE 0x0A   // degC
#define STC_REG_OCV 0x0D           // 16 bit LE, 0.55 mV/LSB
#define STC_REG_ID 0x18            // reads 0x16
#define STC_REG_RAM 0x20           // 16 bytes battery-backed RAM (Pi/ESP handshake)

#define STC_ID 0x16
#define STC_MODE_VMODE 0x01
#define STC_MODE_GG_RUN 0x10
#define STC_CTRL_BATFAIL 0x08
#define STC_CTRL_PORDET 0x10
#define STC_RAM_TESTWORD 0x53A9    // RAM bytes 0-1 (LE)
#define STC_RAM_SEED_BYTE 10
#define STC_RAM_SEED_MARK 0x5D     // set by the Linux driver / ESP firmware once seeded
#define STC_RAM_CRC_BYTE 15        // CRC-8 poly 0x07 init 0 over bytes 0..14

// Where the percentage shown to Windows comes from (DiagSocSource)
typedef enum _BT_SOC_SOURCE {
    BtSocNone = 0,        // nothing read yet / data too old: Windows sees "unknown"
    BtSocGauge = 1,       // STC3117 REG_SOC, gauge running and seeded by Linux or the ESP32
    BtSocEstimate = 2,    // gauge not seeded (or not running): open-circuit-voltage estimate
    BtSocStale = 3        // gauge unreachable (mux on the ESP32 side): last good value, still young
} BT_SOC_SOURCE;

typedef struct _BT_CONFIG {
    ULONG Disable;
    ULONG Bar1High, Bar1Low;     // RP1 peripheral BAR (CPU physical), default 0x1F_00000000
    ULONG HalfPeriodUs;          // bit-bang half SCL period (5 = ~100 kHz)
    ULONG PollIntervalSec;       // gauge poll period
    ULONG StaleSeconds;          // keep the last reading this long while the gauge does not answer
    ULONG DesignCapacityMah;     // pack capacity
    ULONG NominalVoltageMv;      // mAh -> mWh
    ULONG SenseMicroOhm;         // shunt (U37 = 10 mOhm)
    ULONG RintMilliOhm;          // pack internal resistance for the voltage estimate
    ULONG ChargeThresholdMa;     // I > +this -> charging
    ULONG OnlineThresholdMa;     // I >= -this -> external power present (see README)
    ULONG UseVoltageEstimate;    // 1 = estimate from voltage when the gauge is not seeded
    ULONG ForcePinClaim;         // 1 = take GPIO38/39 whatever their function
    ULONG AcceptI2c6Function;    // 1 = GPIO38/39 on FUNCSEL 3 (RP1 I2C6, no Windows driver) may be taken
    ULONG ProbeOnly;             // 1 = map RP1, record GPIO38/39 state (DiagBoot*), claim nothing, no I2C
} BT_CONFIG;

typedef struct _BT_RP1 {
    PHYSICAL_ADDRESS Bar1;
    PUCHAR IoBank2, Rio2, Pads2;
    ULONG ChipId;
    ULONG SavedCtrl[2], SavedPad[2], SavedOut, SavedOe;
    BOOLEAN Mapped, PinsClaimed;
} BT_RP1;

// One reading of the gauge (raw facts, before any policy)
typedef struct _BT_SAMPLE {
    UCHAR Mode, Ctrl, Id;
    USHORT RawSoc, Counter, RawOcv;
    LONG CurrentMa;              // + = charging
    ULONG VoltageMv;
    LONG TemperatureC;
    UCHAR Ram[16];
    BOOLEAN RamValid;            // testword + CRC good
    BOOLEAN Seeded;              // RamValid and seed mark present
} BT_SAMPLE;

// What Windows is told; protected by StateLock
typedef struct _BT_STATE {
    ULONG Tag;                   // BATTERY_TAG_INVALID until the gauge was read once
    BATTERY_INFORMATION Info;
    BATTERY_STATUS Status;
    ULONG TemperatureDeciK;      // 0 = unknown
    ULONG Percent;               // 0..100, or 0xFFFFFFFF
    BT_SOC_SOURCE Source;
    BATTERY_NOTIFY Notify;       // criteria from the class driver
    BOOLEAN NotifySet;
} BT_STATE;

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE Device;
    BT_CONFIG Cfg;
    BT_RP1 Rp1;

    WDFWAITLOCK ClassLock;       // guards ClassHandle
    PVOID ClassHandle;
    WMILIB_CONTEXT WmiLib;
    UNICODE_STRING RegistryPath;

    WDFWAITLOCK StateLock;
    BT_STATE St;
    ULONG NextTag;

    BOOLEAN HwOk;                // pins claimed and RP1 mapped
    BOOLEAN GuardArmed, SafeMode;
    ULONG GuardAtStart, GuardClearValue;

    PKTHREAD Thread;
    KEVENT StopEvent;
    LARGE_INTEGER StartTime;

    // poll state (thread only)
    BT_SAMPLE Last;
    BOOLEAN HaveLast;
    BOOLEAN StateOk;             // DiagState currently says "gauge OK..."
    LONGLONG LastGoodTime;       // KeQueryInterruptTime units
    LONG SmoothCurrentMa;
    BOOLEAN SmoothValid;
    BOOLEAN Online;              // debounced external power
    ULONG OnlineVotes;
    ULONG NotifiedPowerState, NotifiedCapacity;
    BT_SOC_SOURCE NotifiedSource;
    ULONG NotifiedTag;

    ULONG Polls, Reads, I2cErrors, ConsecutiveErrors, Notifies;
    ULONG LastXferUs, MaxXferUs;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, BtGetContext)

// driver.c
VOID BtDiagULong(PCWSTR Name, ULONG Value);
VOID BtDiagString(PCWSTR Name, PCWSTR Value);

// rp1i2c.c (bit-banged I2C on RP1 GPIO38 = SDA, GPIO39 = SCL)
NTSTATUS Rp1Open(PDEVICE_CONTEXT Ctx);
VOID Rp1Close(PDEVICE_CONTEXT Ctx);
NTSTATUS Rp1Transfer(PDEVICE_CONTEXT Ctx, UCHAR Addr, const UCHAR *Write, ULONG WriteLength,
                     PUCHAR Read, ULONG ReadLength);
VOID Rp1WritePinDiag(PDEVICE_CONTEXT Ctx, PCWSTR Prefix);

// gauge.c
NTSTATUS GaugeRead(PDEVICE_CONTEXT Ctx, BT_SAMPLE *S);
ULONG GaugeEstimatePercentX10(LONG VoltageMv, LONG CurrentMa, ULONG RintMilliOhm);
UCHAR GaugeCrc8(const UCHAR *Data, ULONG Length);

// battery.c
NTSTATUS BattClassInit(PDEVICE_CONTEXT Ctx);
VOID BattClassUnload(PDEVICE_CONTEXT Ctx);
VOID BattInitState(PDEVICE_CONTEXT Ctx);
VOID BattUpdate(PDEVICE_CONTEXT Ctx, const BT_SAMPLE *S, BOOLEAN Fresh);
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BtPreprocessDeviceControl;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BtPreprocessSystemControl;
