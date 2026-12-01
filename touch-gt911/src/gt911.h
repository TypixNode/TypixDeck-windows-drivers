// SPDX-License-Identifier: MIT
// Goodix GT911 touch controller -> Windows HID touch screen (VHF source driver).
#pragma once

#include <ntddk.h>
#include <stdarg.h>
#include <wdf.h>
#include <vhf.h>
#include <ntstrsafe.h>

#define GT_POOL_TAG 'T19G'

#define GT_MAX_CONTACTS 5          // GT911 reports at most 5 points
#define GT_HID_MAX_X 1023          // HID logical range = panel pixels
#define GT_HID_MAX_Y 767

#define GT_REPORTID_TOUCH 1
#define GT_REPORTID_MAXCOUNT 2

// GT911 registers (16-bit, big endian on the wire)
#define GT_REG_CONFIG_VERSION 0x8047
#define GT_REG_TOUCH_NUMBER 0x804C
#define GT_REG_MODULE_SWITCH1 0x804D
#define GT_REG_PRODUCT_ID 0x8140   // 0x8140..0x814A: id[4] fw[2] x[2] y[2] sensor
#define GT_REG_STATUS 0x814E
#define GT_REG_POINTS 0x814F
#define GT_POINT_SIZE 8

typedef enum _GT_BACKEND {
    GtBackendNone = 0,
    GtBackendRp1Gpio = 1,   // root-enumerated: bit-banged I2C on RP1 GPIO10/11
    GtBackendSpb = 2        // ACPI-enumerated: I2cSerialBusV2 + optional GpioInt
} GT_BACKEND;

typedef struct _GT_CONFIG {
    ULONG Disable;
    ULONG Bar1High, Bar1Low;    // RP1 peripheral BAR (CPU physical), default 0x1F_00000000
    ULONG I2cAddress;           // 0 = probe 0x5D then 0x14
    ULONG HalfPeriodUs;         // bit-bang half SCL period
    ULONG PollIntervalMs;       // while touched
    ULONG IdlePollIntervalMs;   // while nothing is touched
    ULONG SwapXY, InvertX, InvertY;
    ULONG PhysWidth, PhysHeight; // 0.1 mm units, for the HID descriptor
    ULONG LogContacts;          // 1 = append contact reports to LogPath (default 0)
    ULONG ForcePinClaim;        // 1 = take GPIO10/11 even if another function is selected
    WCHAR LogPath[128];
} GT_CONFIG;

typedef struct _GT_RP1 {
    PHYSICAL_ADDRESS Bar1;
    PUCHAR IoBank0, Rio0, Pads0;
    ULONG ChipId;
    ULONG SavedCtrl[2], SavedPad[2], SavedOut, SavedOe;
    BOOLEAN Mapped, PinsClaimed;
} GT_RP1;

typedef struct _GT_SPB {
    LARGE_INTEGER ConnectionId;
    BOOLEAN HasConnection;
    WDFIOTARGET Target;
    WDFINTERRUPT Interrupt;
} GT_SPB;

typedef struct _GT_CONTACT {
    UCHAR Id;
    USHORT X, Y;        // HID logical
    USHORT RawX, RawY;  // as reported by the chip
} GT_CONTACT;

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE Device;
    GT_CONFIG Cfg;
    GT_BACKEND Backend;
    GT_RP1 Rp1;
    GT_SPB Spb;
    UCHAR Addr;
    BOOLEAN ChipOk;
    BOOLEAN GuardArmed;         // StartGuard is raised for this start; GuardComplete lowers it
    BOOLEAN SafeMode;           // StartGuard was >= 2: no hardware access this boot
    ULONG GuardAtStart;         // StartGuard as read at start
    ULONG GuardClearValue;      // written by GuardComplete: 0 (hardware start) or 1 (safe mode)
    USHORT ResX, ResY;
    VHFHANDLE Vhf;

    PKTHREAD Thread;
    PEX_TIMER Timer;
    KEVENT StopEvent;
    KEVENT TickEvent;
    LARGE_INTEGER StartTime;
    LONGLONG LastDiagFlush;

    GT_CONTACT Prev[GT_MAX_CONTACTS];
    ULONG PrevCount;

    ULONG Reports, Polls, I2cErrors, ConsecutiveErrors, LastXferUs, MaxXferUs;
    HANDLE LogFile;
    ULONG LogBytes;

    UCHAR ReportDescriptor[512];
    USHORT ReportDescriptorLength;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GtGetContext)

#pragma pack(push, 1)
typedef struct _GT_HID_FINGER {
    UCHAR Flags;        // bit0 tip switch, bit1 in range
    UCHAR ContactId;
    USHORT X;
    USHORT Y;
} GT_HID_FINGER;

typedef struct _GT_HID_TOUCH_REPORT {
    UCHAR ReportId;
    GT_HID_FINGER Finger[GT_MAX_CONTACTS];
    USHORT ScanTime;    // 100 us units
    UCHAR ContactCount;
} GT_HID_TOUCH_REPORT;
#pragma pack(pop)

// driver.c
VOID GtDiagULong(PDEVICE_CONTEXT Ctx, PCWSTR Name, ULONG Value);
VOID GtDiagString(PDEVICE_CONTEXT Ctx, PCWSTR Name, PCWSTR Value);
VOID GtLog(PDEVICE_CONTEXT Ctx, PCSTR Format, ...);

// rp1i2c.c (bit-banged I2C on RP1 GPIO10 = SDA, GPIO11 = SCL)
NTSTATUS Rp1Open(PDEVICE_CONTEXT Ctx);
VOID Rp1Close(PDEVICE_CONTEXT Ctx);
BOOLEAN Rp1Probe(PDEVICE_CONTEXT Ctx, UCHAR Addr);
NTSTATUS Rp1Transfer(PDEVICE_CONTEXT Ctx, UCHAR Addr, const UCHAR *Write, ULONG WriteLength,
                     PUCHAR Read, ULONG ReadLength);
VOID Rp1WritePinDiag(PDEVICE_CONTEXT Ctx, PCWSTR Prefix);

// spb.c
NTSTATUS SpbPrepare(PDEVICE_CONTEXT Ctx, WDFCMRESLIST Raw, WDFCMRESLIST Translated);
NTSTATUS SpbOpen(PDEVICE_CONTEXT Ctx);
VOID SpbClose(PDEVICE_CONTEXT Ctx);
NTSTATUS SpbTransfer(PDEVICE_CONTEXT Ctx, const UCHAR *Write, ULONG WriteLength, PUCHAR Read, ULONG ReadLength);

// hid.c
VOID HidBuildDescriptor(PDEVICE_CONTEXT Ctx);
NTSTATUS HidStart(PDEVICE_CONTEXT Ctx);
VOID HidStop(PDEVICE_CONTEXT Ctx);
VOID HidSubmit(PDEVICE_CONTEXT Ctx, const GT_CONTACT *Down, ULONG DownCount);
