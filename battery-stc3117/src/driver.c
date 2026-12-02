// SPDX-License-Identifier: MIT
// Copyright (c) 2026 TypixNode
//
// STC3117 battery: device lifetime, crash guard, poll thread, diagnostics.
//
// Root-enumerated (Root\TypixDeckStc3117), no hardware resources: the gauge is
// reached by bit-banging RP1 GPIO38/39 (rp1i2c.c). Diagnostics go to
// HKLM\SYSTEM\CurrentControlSet\Services\Stc3117Batt\Parameters (Diag*).
//
// Safety rules (see README):
//  * never writes a gauge register (gauge.c is read-only);
//  * any I2C failure only leaves the last reading in place (for StaleSeconds),
//    then "unknown" - nothing is retried in a tight loop and nothing waits
//    without a bound;
//  * never reports BATTERY_CRITICAL;
//  * crash guard (StartGuard) identical in behaviour to touch-gt911.
#include "stc3117batt.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BtEvtDeviceAdd;
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT BtEvtSelfManagedIoInit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_RESTART BtEvtSelfManagedIoRestart;
EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND BtEvtSelfManagedIoSuspend;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP BtEvtSelfManagedIoCleanup;
EVT_WDF_DEVICE_QUERY_STOP BtEvtQueryStop;
KSTART_ROUTINE BtThread;

// Crash guard (registry value StartGuard = number of consecutive starts that
// touched hardware and did not reach BT_GUARD_CLEAR_SECONDS):
//   0, 1  start normally; write StartGuard + 1 before touching hardware,
//         write 0 once the start has run BT_GUARD_CLEAR_SECONDS (or the
//         transport failed cleanly, or the device stopped cleanly).
//   >= 2  safe mode for this boot: no hardware access, Windows sees no
//         battery. After BT_GUARD_CLEAR_SECONDS (or a clean stop) write 1, so
//         the next boot retries the hardware once; if that retry also dies the
//         value is 2 again and the boot after it is safe again.
#define BT_GUARD_CLEAR_SECONDS 30
#define BT_GUARD_SAFE_MODE 2

// ---------------------------------------------------------------- registry

static NTSTATUS OpenParams(WDFKEY *Key)
{
    return WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ | KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, Key);
}

static ULONG QueryULong(WDFKEY Key, PCWSTR Name, ULONG Default)
{
    UNICODE_STRING n;
    ULONG v;
    RtlInitUnicodeString(&n, Name);
    return NT_SUCCESS(WdfRegistryQueryULong(Key, &n, &v)) ? v : Default;
}

VOID BtDiagULong(PCWSTR Name, ULONG Value)
{
    WDFKEY key;
    UNICODE_STRING n;
    if (!NT_SUCCESS(OpenParams(&key))) return;
    RtlInitUnicodeString(&n, Name);
    (void)WdfRegistryAssignULong(key, &n, Value);
    WdfRegistryClose(key);
}

VOID BtDiagString(PCWSTR Name, PCWSTR Value)
{
    WDFKEY key;
    UNICODE_STRING n, v;
    if (!NT_SUCCESS(OpenParams(&key))) return;
    RtlInitUnicodeString(&n, Name);
    RtlInitUnicodeString(&v, Value);
    (void)WdfRegistryAssignUnicodeString(key, &n, &v);
    WdfRegistryClose(key);
}

static VOID SetGuard(ULONG Value)
{
    WDFKEY key;
    UNICODE_STRING n;
    if (!NT_SUCCESS(OpenParams(&key))) return;
    RtlInitUnicodeString(&n, L"StartGuard");
    (void)WdfRegistryAssignULong(key, &n, Value);
    (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));
    WdfRegistryClose(key);
}

static VOID GuardComplete(PDEVICE_CONTEXT Ctx)
{
    if (!Ctx->GuardArmed) return;
    SetGuard(Ctx->GuardClearValue);
    Ctx->GuardArmed = FALSE;
    if (Ctx->SafeMode) {
        WCHAR text[160];
        RtlStringCchPrintfW(text, ARRAYSIZE(text),
                            L"safe mode this boot after %u incomplete starts; StartGuard lowered to 1, "
                            L"hardware will be retried next boot", Ctx->GuardAtStart);
        BtDiagString(L"DiagState", text);
    }
}

static ULONG Clamp(ULONG v, ULONG lo, ULONG hi) { return v < lo ? lo : v > hi ? hi : v; }

static VOID ReadConfig(PDEVICE_CONTEXT Ctx)
{
    BT_CONFIG *c = &Ctx->Cfg;
    WDFKEY key;
    RtlZeroMemory(c, sizeof(*c));
    c->Bar1High = 0x1f;
    c->HalfPeriodUs = 5;
    c->PollIntervalSec = 5;
    c->StaleSeconds = 300;
    c->DesignCapacityMah = 2400;
    c->NominalVoltageMv = 3700;
    c->SenseMicroOhm = 10000;
    c->RintMilliOhm = 140;
    c->ChargeThresholdMa = 20;
    c->OnlineThresholdMa = 80;
    c->UseVoltageEstimate = 1;
    c->AcceptI2c6Function = 1;
    if (NT_SUCCESS(OpenParams(&key))) {
        c->Disable = QueryULong(key, L"Disable", 0);
        c->Bar1High = QueryULong(key, L"Rp1Bar1High", c->Bar1High);
        c->Bar1Low = QueryULong(key, L"Rp1Bar1Low", c->Bar1Low);
        c->HalfPeriodUs = QueryULong(key, L"HalfPeriodUs", c->HalfPeriodUs);
        c->PollIntervalSec = QueryULong(key, L"PollIntervalSec", c->PollIntervalSec);
        c->StaleSeconds = QueryULong(key, L"StaleSeconds", c->StaleSeconds);
        c->DesignCapacityMah = QueryULong(key, L"DesignCapacityMah", c->DesignCapacityMah);
        c->NominalVoltageMv = QueryULong(key, L"NominalVoltageMv", c->NominalVoltageMv);
        c->SenseMicroOhm = QueryULong(key, L"SenseMicroOhm", c->SenseMicroOhm);
        c->RintMilliOhm = QueryULong(key, L"RintMilliOhm", c->RintMilliOhm);
        c->ChargeThresholdMa = QueryULong(key, L"ChargeThresholdMa", c->ChargeThresholdMa);
        c->OnlineThresholdMa = QueryULong(key, L"OnlineThresholdMa", c->OnlineThresholdMa);
        c->UseVoltageEstimate = QueryULong(key, L"UseVoltageEstimate", c->UseVoltageEstimate);
        c->ForcePinClaim = QueryULong(key, L"ForcePinClaim", 0);
        c->AcceptI2c6Function = QueryULong(key, L"AcceptI2c6Function", c->AcceptI2c6Function);
        c->ProbeOnly = QueryULong(key, L"ProbeOnly", 0);
        WdfRegistryClose(key);
    }
    c->HalfPeriodUs = Clamp(c->HalfPeriodUs, 2, 50);
    c->PollIntervalSec = Clamp(c->PollIntervalSec, 2, 60);
    c->StaleSeconds = Clamp(c->StaleSeconds, c->PollIntervalSec * 2, 3600);
    c->DesignCapacityMah = Clamp(c->DesignCapacityMah, 100, 20000);
    c->NominalVoltageMv = Clamp(c->NominalVoltageMv, 3000, 4400);
    c->SenseMicroOhm = Clamp(c->SenseMicroOhm, 1000, 100000);
    c->RintMilliOhm = Clamp(c->RintMilliOhm, 0, 1000);
    c->ChargeThresholdMa = Clamp(c->ChargeThresholdMa, 1, 1000);
    c->OnlineThresholdMa = Clamp(c->OnlineThresholdMa, 0, 2000);
}

// ---------------------------------------------------------------- polling

static VOID WriteSampleDiag(PDEVICE_CONTEXT Ctx, const BT_SAMPLE *S)
{
    BtDiagULong(L"DiagGaugeMode", S->Mode);
    BtDiagULong(L"DiagGaugeCtrl", S->Ctrl);
    BtDiagULong(L"DiagGaugeRawSoc", S->RawSoc);
    BtDiagULong(L"DiagGaugeCounter", S->Counter);
    BtDiagULong(L"DiagVoltageMv", S->VoltageMv);
    BtDiagULong(L"DiagCurrentMa", (ULONG)S->CurrentMa);   // signed, + = charging
    BtDiagULong(L"DiagTemperatureC", (ULONG)S->TemperatureC);
    BtDiagULong(L"DiagGaugeOcvMv", ((ULONG)S->RawOcv * 9011u / 4096u + 2) / 4);
    BtDiagULong(L"DiagRamValid", S->RamValid);
    BtDiagULong(L"DiagSeeded", S->Seeded);
    BtDiagULong(L"DiagRamSeedByte", S->Ram[STC_RAM_SEED_BYTE]);
    UNREFERENCED_PARAMETER(Ctx);
}

static VOID BtPoll(PDEVICE_CONTEXT Ctx)
{
    BT_SAMPLE s;
    NTSTATUS status;

    Ctx->Polls++;
    status = GaugeRead(Ctx, &s);
    if (NT_SUCCESS(status)) {
        Ctx->Reads++;
        Ctx->ConsecutiveErrors = 0;
        Ctx->Last = s;
        Ctx->HaveLast = TRUE;
        Ctx->LastGoodTime = (LONGLONG)KeQueryInterruptTime();
        WriteSampleDiag(Ctx, &s);
        BattUpdate(Ctx, &s, TRUE);
        if (!Ctx->StateOk) {
            BtDiagString(L"DiagState", s.Seeded ? L"gauge OK" : L"gauge OK, not seeded (percentage is a voltage estimate)");
            Ctx->StateOk = TRUE;
        }
        return;
    }
    Ctx->I2cErrors++;
    BtDiagULong(L"DiagLastError", (ULONG)status);
    if (++Ctx->ConsecutiveErrors == 1) Rp1WritePinDiag(Ctx, L"DiagErr");
    if (Ctx->ConsecutiveErrors == 3) {
        BtDiagString(L"DiagState", L"gauge not answering (mux on the ESP32 side, or wiring); last reading kept for StaleSeconds");
        Ctx->StateOk = FALSE;   // the next good read rewrites DiagState
    }
    BattUpdate(Ctx, Ctx->HaveLast ? &Ctx->Last : NULL, FALSE);
}

_Use_decl_annotations_
VOID BtThread(PVOID Context)
{
    PDEVICE_CONTEXT ctx = Context;
    LARGE_INTEGER timeout, now;
    LONGLONG nextPoll = 0;

    for (;;) {
        NTSTATUS w;
        KeQuerySystemTimePrecise(&now);
        if (ctx->HwOk && now.QuadPart >= nextPoll) {
            BtPoll(ctx);
            nextPoll = now.QuadPart + (LONGLONG)ctx->Cfg.PollIntervalSec * 10000000LL;
            BtDiagULong(L"DiagPolls", ctx->Polls);
            BtDiagULong(L"DiagI2cErrors", ctx->I2cErrors);
            BtDiagULong(L"DiagXferUs", ctx->LastXferUs);
            BtDiagULong(L"DiagMaxXferUs", ctx->MaxXferUs);
            BtDiagULong(L"DiagNotifies", ctx->Notifies);
        }
        if (ctx->GuardArmed && now.QuadPart - ctx->StartTime.QuadPart > BT_GUARD_CLEAR_SECONDS * 10000000LL)
            GuardComplete(ctx);
        if (!ctx->HwOk && !ctx->GuardArmed) break;   // safe mode: the guard timer was the only job

        // Sleep until the next poll (or 1 s while the guard is armed). A
        // normal-resolution wait: no high-resolution timer, no busy loop.
        timeout.QuadPart = -(LONGLONG)(ctx->GuardArmed ? 1 : ctx->Cfg.PollIntervalSec) * 10000000LL;
        w = KeWaitForSingleObject(&ctx->StopEvent, Executive, KernelMode, FALSE, &timeout);
        if (w == STATUS_WAIT_0) break;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS ThreadStart(PDEVICE_CONTEXT Ctx)
{
    HANDLE h;
    NTSTATUS status;
    if (Ctx->Thread) return STATUS_SUCCESS;
    KeClearEvent(&Ctx->StopEvent);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, BtThread, Ctx);
    if (!NT_SUCCESS(status)) return status;
    status = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&Ctx->Thread, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(status)) {
        KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
        Ctx->Thread = NULL;
    }
    return status;
}

static VOID ThreadStop(PDEVICE_CONTEXT Ctx)
{
    if (!Ctx->Thread) return;
    KeSetEvent(&Ctx->StopEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(Ctx->Thread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(Ctx->Thread);
    Ctx->Thread = NULL;
}

// ---------------------------------------------------------------- PnP

_Use_decl_annotations_
NTSTATUS BtEvtSelfManagedIoInit(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = BtGetContext(Device);
    NTSTATUS status;
    WDFKEY key;

    KeQuerySystemTimePrecise(&ctx->StartTime);
    BtDiagString(L"DiagState", L"starting");

    // Register with battc first: with no tag (BATTERY_TAG_INVALID) Windows
    // simply sees "no battery" until the first good reading.
    status = BattClassInit(ctx);
    BtDiagULong(L"DiagClassInitStatus", (ULONG)status);
    if (!NT_SUCCESS(status)) {
        BtDiagString(L"DiagState", L"BatteryClassInitializeDevice failed");
        return STATUS_SUCCESS;   // stay loaded for diagnostics; no hardware touched
    }
    if (ctx->Cfg.Disable) { BtDiagString(L"DiagState", L"disabled by registry (Disable=1)"); return STATUS_SUCCESS; }

    ctx->GuardAtStart = 0;
    if (NT_SUCCESS(OpenParams(&key))) {
        ctx->GuardAtStart = QueryULong(key, L"StartGuard", 0);
        WdfRegistryClose(key);
    }
    BtDiagULong(L"DiagStartGuardAtStart", ctx->GuardAtStart);
    if (ctx->GuardAtStart >= BT_GUARD_SAFE_MODE) {
        WCHAR text[160];
        WDFKEY dk;
        ULONG boots = 0;
        if (NT_SUCCESS(OpenParams(&dk))) { boots = QueryULong(dk, L"DiagSafeModeBoots", 0); WdfRegistryClose(dk); }
        BtDiagULong(L"DiagSafeModeBoots", boots + 1);
        RtlStringCchPrintfW(text, ARRAYSIZE(text),
                            L"safe mode this boot after %u incomplete starts; hardware not touched; "
                            L"will retry next boot (after %u s)", ctx->GuardAtStart, BT_GUARD_CLEAR_SECONDS);
        BtDiagString(L"DiagState", text);
        ctx->SafeMode = TRUE;
        ctx->GuardClearValue = BT_GUARD_SAFE_MODE - 1;
        ctx->GuardArmed = TRUE;
        status = ThreadStart(ctx);
        BtDiagULong(L"DiagThreadStatus", (ULONG)status);
        if (!NT_SUCCESS(status)) GuardComplete(ctx);
        return STATUS_SUCCESS;
    }
    if (ctx->GuardAtStart)
        BtDiagString(L"DiagState", L"starting (previous start did not complete; one more incomplete start enables safe mode)");
    SetGuard(ctx->GuardAtStart + 1);
    ctx->GuardClearValue = 0;
    ctx->GuardArmed = TRUE;

    status = Rp1Open(ctx);
    BtDiagULong(L"DiagOpenStatus", (ULONG)status);
    if (!NT_SUCCESS(status)) {
        GuardComplete(ctx);
        return STATUS_SUCCESS;   // no battery shown, driver stays loaded for diagnostics
    }
    ctx->HwOk = TRUE;
    BtDiagString(L"DiagState", L"pins claimed, polling gauge");
    status = ThreadStart(ctx);
    BtDiagULong(L"DiagThreadStatus", (ULONG)status);
    if (!NT_SUCCESS(status)) {
        ctx->HwOk = FALSE;
        Rp1Close(ctx);
        GuardComplete(ctx);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS BtEvtSelfManagedIoSuspend(WDFDEVICE Device)
{
    ThreadStop(BtGetContext(Device));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS BtEvtSelfManagedIoRestart(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = BtGetContext(Device);
    if (ctx->HwOk || ctx->GuardArmed) (void)ThreadStart(ctx);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID BtEvtSelfManagedIoCleanup(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = BtGetContext(Device);
    ThreadStop(ctx);
    BattClassUnload(ctx);
    if (ctx->HwOk || ctx->Rp1.Mapped) Rp1Close(ctx);
    ctx->HwOk = FALSE;
    GuardComplete(ctx);   // clean stop: the start did not crash the machine
    BtDiagString(L"DiagState", L"stopped");
}

// Refuse PnP rebalance stops: after a stop battc would be gone while battery
// IOCTLs could still be pending in the stack (same reasoning as simbatt).
// Remove and disable are not affected.
_Use_decl_annotations_
NTSTATUS BtEvtQueryStop(WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Device);
    return STATUS_UNSUCCESSFUL;
}

_Use_decl_annotations_
NTSTATUS BtEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceSelfManagedIoInit = BtEvtSelfManagedIoInit;
    pnp.EvtDeviceSelfManagedIoSuspend = BtEvtSelfManagedIoSuspend;
    pnp.EvtDeviceSelfManagedIoRestart = BtEvtSelfManagedIoRestart;
    pnp.EvtDeviceSelfManagedIoCleanup = BtEvtSelfManagedIoCleanup;
    pnp.EvtDeviceQueryStop = BtEvtQueryStop;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, BtPreprocessDeviceControl, IRP_MJ_DEVICE_CONTROL, NULL, 0);
    if (!NT_SUCCESS(status)) return status;
    status = WdfDeviceInitAssignWdmIrpPreprocessCallback(Init, BtPreprocessSystemControl, IRP_MJ_SYSTEM_CONTROL, NULL, 0);
    if (!NT_SUCCESS(status)) return status;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
    status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;
    ctx = BtGetContext(device);
    ctx->Device = device;
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);

    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWaitLockCreate(&attr, &ctx->ClassLock);
    if (!NT_SUCCESS(status)) return status;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWaitLockCreate(&attr, &ctx->StateLock);
    if (!NT_SUCCESS(status)) return status;

    // WMI registration needs the driver's registry path (valid while the driver is loaded)
    RtlInitUnicodeString(&ctx->RegistryPath, WdfDriverGetRegistryPath(WdfGetDriver()));

    ReadConfig(ctx);
    BattInitState(ctx);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, BtEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
