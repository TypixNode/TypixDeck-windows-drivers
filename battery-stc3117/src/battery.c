// SPDX-License-Identifier: MIT
// Copyright (c) 2026 TypixNode
//
// Battery class (battc.sys) miniport callbacks and the policy that turns a
// gauge reading into what Windows shows.
//
// How Windows uses this (see README "How Windows decides the taskbar icon"):
//  * battc.sys registers GUID_DEVICE_BATTERY for this device; the composite
//    battery (compbatt.sys) adds up Capacity / FullChargedCapacity of every
//    battery with BATTERY_SYSTEM_BATTERY set -> the percentage.
//  * The AC line status reported by GetSystemPowerStatus and the plug icon
//    come from BATTERY_POWER_ON_LINE in PowerState when the system has no AC
//    adapter device of its own (this board has none in ACPI).
//  * BATTERY_CRITICAL in PowerState makes the power manager run the critical
//    battery action at once. This driver never sets it.
#include "stc3117batt.h"

BCLASS_QUERY_TAG_CALLBACK BtQueryTag;
BCLASS_QUERY_INFORMATION_CALLBACK BtQueryInformation;
BCLASS_SET_INFORMATION_CALLBACK BtSetInformation;
BCLASS_QUERY_STATUS_CALLBACK BtQueryStatus;
BCLASS_SET_STATUS_NOTIFY_CALLBACK BtSetStatusNotify;
BCLASS_DISABLE_STATUS_NOTIFY_CALLBACK BtDisableStatusNotify;
WMI_QUERY_REGINFO_CALLBACK BtQueryWmiRegInfo;
WMI_QUERY_DATABLOCK_CALLBACK BtQueryWmiDataBlock;

static const WCHAR DeviceName[] = L"TypixDeck battery (STC3117)";
static const WCHAR ManufacturerName[] = L"TypixNode";
static const WCHAR UniqueIdPrefix[] = L"TPDK-STC3117-";

#define UNKNOWN_PERCENT 0xFFFFFFFFu

// ---------------------------------------------------------------- state

VOID BattInitState(PDEVICE_CONTEXT Ctx)
{
    BT_STATE *s = &Ctx->St;
    ULONG mwh = (ULONG)(((ULONGLONG)Ctx->Cfg.DesignCapacityMah * Ctx->Cfg.NominalVoltageMv) / 1000);
    RtlZeroMemory(s, sizeof(*s));
    s->Tag = BATTERY_TAG_INVALID;
    s->Info.Capabilities = BATTERY_SYSTEM_BATTERY;
    s->Info.Technology = 1;                       // rechargeable
    RtlCopyMemory(s->Info.Chemistry, "LION", 4);  // Li-ion polymer pack
    s->Info.DesignedCapacity = mwh;
    s->Info.FullChargedCapacity = mwh;            // the gauge does not learn capacity
    s->Info.DefaultAlert1 = mwh * 5 / 100;        // OEM "low" level
    s->Info.DefaultAlert2 = mwh * 10 / 100;       // OEM "warning" level
    s->Info.CriticalBias = 0;
    s->Info.CycleCount = 0;
    s->Status.PowerState = 0;
    s->Status.Capacity = BATTERY_UNKNOWN_CAPACITY;
    s->Status.Voltage = BATTERY_UNKNOWN_VOLTAGE;
    s->Status.Rate = BATTERY_UNKNOWN_RATE;
    s->Percent = UNKNOWN_PERCENT;
    s->Source = BtSocNone;
    Ctx->NextTag = 1;
    Ctx->NotifiedTag = BATTERY_TAG_INVALID;
    Ctx->NotifiedCapacity = BATTERY_UNKNOWN_CAPACITY;
}

static VOID Notify(PDEVICE_CONTEXT Ctx)
{
    WdfWaitLockAcquire(Ctx->ClassLock, NULL);
    if (Ctx->ClassHandle) {
        (void)BatteryClassStatusNotify(Ctx->ClassHandle);
        Ctx->Notifies++;
    }
    WdfWaitLockRelease(Ctx->ClassLock);
}

// Called by the poll thread after every poll. Fresh = S is a good reading from
// this poll; otherwise S is the last good reading (or NULL if there is none).
VOID BattUpdate(PDEVICE_CONTEXT Ctx, const BT_SAMPLE *S, BOOLEAN Fresh)
{
    BT_STATE *s = &Ctx->St;
    BT_CONFIG *c = &Ctx->Cfg;
    ULONG fullMwh = s->Info.FullChargedCapacity;
    ULONG percentX10 = UNKNOWN_PERCENT;
    BT_SOC_SOURCE source = BtSocNone;
    ULONG powerState = 0, capacity = BATTERY_UNKNOWN_CAPACITY, voltage = BATTERY_UNKNOWN_VOLTAGE;
    LONG rate = (LONG)BATTERY_UNKNOWN_RATE;
    ULONG tempDeciK = 0;
    BOOLEAN currentValid = FALSE, removed = FALSE, crossed = FALSE;
    LONG cur = 0;
    LONGLONG now = (LONGLONG)KeQueryInterruptTime();
    BOOLEAN young = S && (now - Ctx->LastGoodTime) < (LONGLONG)c->StaleSeconds * 10000000LL;

    if (S && (Fresh || young)) {
        BOOLEAN running = (S->Mode & STC_MODE_GG_RUN) != 0;
        BOOLEAN vmode = (S->Mode & STC_MODE_VMODE) != 0;
        removed = (S->Ctrl & STC_CTRL_BATFAIL) != 0;

        // current: valid in mixed mode once the gauge has a few conversions
        currentValid = running && !vmode && S->Counter > 4;
        if (currentValid) {
            if (Fresh) {
                // light smoothing for Rate and the on-line decision (alpha 1/2)
                Ctx->SmoothCurrentMa = Ctx->SmoothValid ? (Ctx->SmoothCurrentMa + S->CurrentMa) / 2 : S->CurrentMa;
                Ctx->SmoothValid = TRUE;
            }
            cur = Ctx->SmoothCurrentMa;
        } else if (Fresh) {
            Ctx->SmoothValid = FALSE;
        }

        if (S->VoltageMv >= 2500 && S->VoltageMv <= 4600) voltage = S->VoltageMv;

        if (running && S->Seeded && S->Counter > 4) {
            percentX10 = ((ULONG)S->RawSoc * 10 + 256) / 512;
            source = Fresh ? BtSocGauge : BtSocStale;
        } else if (c->UseVoltageEstimate && voltage != BATTERY_UNKNOWN_VOLTAGE) {
            percentX10 = GaugeEstimatePercentX10((LONG)voltage, currentValid ? cur : 0, c->RintMilliOhm);
            source = Fresh ? BtSocEstimate : BtSocStale;
        }
        if (percentX10 != UNKNOWN_PERCENT && percentX10 > 1000) percentX10 = 1000;

        if (S->TemperatureC > -40 && S->TemperatureC < 100)
            tempDeciK = (ULONG)((S->TemperatureC * 10) + 2732);

        // External power. The pack feeds the system through the boost
        // converter and the charger (SLM6610, no power path) feeds the pack
        // node, so the gauge sees charger current minus system load:
        //   I > +ChargeThresholdMa     charging -> on line
        //   I >= -OnlineThresholdMa    charger is carrying the load (full) -> on line
        //   otherwise                  on battery (or a load larger than the charger)
        // Two agreeing polls are needed to change the decision.
        if (currentValid && Fresh) {
            BOOLEAN want = cur > -(LONG)c->OnlineThresholdMa;
            if (want != Ctx->Online) {
                if (++Ctx->OnlineVotes >= 2) { Ctx->Online = want; Ctx->OnlineVotes = 0; }
            } else {
                Ctx->OnlineVotes = 0;
            }
        }
        if (currentValid) {
            if (Ctx->Online) powerState |= BATTERY_POWER_ON_LINE;
            if (cur > (LONG)c->ChargeThresholdMa) powerState |= BATTERY_CHARGING | BATTERY_POWER_ON_LINE;
            else if (!Ctx->Online && cur < 0) powerState |= BATTERY_DISCHARGING;
            if (voltage != BATTERY_UNKNOWN_VOLTAGE) {
                rate = (LONG)(((LONGLONG)voltage * cur) / 1000);   // mW, negative = discharging
                if ((powerState & BATTERY_DISCHARGING) && rate >= 0) rate = -1;
                if ((powerState & BATTERY_CHARGING) && rate <= 0) rate = 1;
                if (!(powerState & (BATTERY_CHARGING | BATTERY_DISCHARGING))) rate = 0;
            }
        }
        if (percentX10 != UNKNOWN_PERCENT)
            capacity = (ULONG)(((ULONGLONG)fullMwh * percentX10 + 500) / 1000);
    }

    WdfWaitLockAcquire(Ctx->StateLock, NULL);
    if (removed) {
        s->Tag = BATTERY_TAG_INVALID;   // BATFAIL: battery disconnected
    } else if (s->Tag == BATTERY_TAG_INVALID && S && Fresh) {
        s->Tag = Ctx->NextTag++;
        if (Ctx->NextTag == BATTERY_TAG_INVALID) Ctx->NextTag = 1;   // BATTERY_TAG_INVALID is 0
    }
    s->Status.PowerState = powerState;
    s->Status.Capacity = capacity;
    s->Status.Voltage = voltage;
    s->Status.Rate = rate;
    s->TemperatureDeciK = tempDeciK;
    s->Percent = percentX10 == UNKNOWN_PERCENT ? UNKNOWN_PERCENT : (percentX10 + 5) / 10;
    s->Source = source;
    if (s->NotifySet && capacity != BATTERY_UNKNOWN_CAPACITY && Ctx->NotifiedCapacity != BATTERY_UNKNOWN_CAPACITY) {
        // crossing one of the limits the class driver asked for
        if ((capacity < s->Notify.LowCapacity) != (Ctx->NotifiedCapacity < s->Notify.LowCapacity)) crossed = TRUE;
        if ((capacity > s->Notify.HighCapacity) != (Ctx->NotifiedCapacity > s->Notify.HighCapacity)) crossed = TRUE;
    }
    WdfWaitLockRelease(Ctx->StateLock);

    // Tell battc when something the user can see changed: tag, power state,
    // >= 1 % capacity, the source (e.g. known -> unknown), or a requested limit.
    {
        ULONG delta = (capacity == BATTERY_UNKNOWN_CAPACITY || Ctx->NotifiedCapacity == BATTERY_UNKNOWN_CAPACITY)
                          ? (capacity != Ctx->NotifiedCapacity ? fullMwh : 0)
                          : (capacity > Ctx->NotifiedCapacity ? capacity - Ctx->NotifiedCapacity : Ctx->NotifiedCapacity - capacity);
        ULONG tag = s->Tag;
        if (tag != Ctx->NotifiedTag || powerState != Ctx->NotifiedPowerState || source != Ctx->NotifiedSource ||
            crossed || delta * 100 >= fullMwh) {
            Ctx->NotifiedTag = tag;
            Ctx->NotifiedPowerState = powerState;
            Ctx->NotifiedCapacity = capacity;
            Ctx->NotifiedSource = source;
            Notify(Ctx);
        }
    }

    BtDiagULong(L"DiagSocSource", source);
    BtDiagULong(L"DiagPercent", s->Percent);
    BtDiagULong(L"DiagPowerState", powerState);
    BtDiagULong(L"DiagCapacityMwh", capacity);
    BtDiagULong(L"DiagRateMw", (ULONG)rate);
    BtDiagULong(L"DiagTag", s->Tag);
    BtDiagULong(L"DiagOnline", Ctx->Online);
}

// ---------------------------------------------------------------- callbacks

_Use_decl_annotations_
NTSTATUS BtQueryTag(PVOID Context, PULONG BatteryTag)
{
    PDEVICE_CONTEXT ctx = Context;
    PAGED_CODE();
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    *BatteryTag = ctx->St.Tag;
    WdfWaitLockRelease(ctx->StateLock);
    return *BatteryTag == BATTERY_TAG_INVALID ? STATUS_NO_SUCH_DEVICE : STATUS_SUCCESS;
}

static NTSTATUS CopyOut(const VOID *Src, ULONG Len, PVOID Buffer, ULONG BufferLength, PULONG ReturnedLength)
{
    *ReturnedLength = Len;
    if (!Buffer || BufferLength < Len) return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(Buffer, Src, Len);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS BtQueryInformation(PVOID Context, ULONG BatteryTag, BATTERY_QUERY_INFORMATION_LEVEL Level, LONG AtRate,
                            PVOID Buffer, ULONG BufferLength, PULONG ReturnedLength)
{
    PDEVICE_CONTEXT ctx = Context;
    NTSTATUS status;
    ULONG value;
    WCHAR text[64];
    size_t len = 0;
    PAGED_CODE();

    *ReturnedLength = 0;
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    if (BatteryTag != ctx->St.Tag || BatteryTag == BATTERY_TAG_INVALID) { status = STATUS_NO_SUCH_DEVICE; goto out; }
    switch (Level) {
    case BatteryInformation:
        status = CopyOut(&ctx->St.Info, sizeof(BATTERY_INFORMATION), Buffer, BufferLength, ReturnedLength);
        break;
    case BatteryEstimatedTime: {
        LONG rate = AtRate ? AtRate : ctx->St.Status.Rate;
        value = BATTERY_UNKNOWN_TIME;
        if (rate < 0 && rate != (LONG)BATTERY_UNKNOWN_RATE && ctx->St.Status.Capacity != BATTERY_UNKNOWN_CAPACITY &&
            (ctx->St.Status.PowerState & BATTERY_DISCHARGING))
            value = (ULONG)(((ULONGLONG)ctx->St.Status.Capacity * 3600) / (ULONG)(-rate));
        status = CopyOut(&value, sizeof(value), Buffer, BufferLength, ReturnedLength);
        break;
    }
    case BatteryTemperature:
        if (!ctx->St.TemperatureDeciK) { status = STATUS_INVALID_DEVICE_REQUEST; break; }
        value = ctx->St.TemperatureDeciK;
        status = CopyOut(&value, sizeof(value), Buffer, BufferLength, ReturnedLength);
        break;
    case BatteryDeviceName:
        status = CopyOut(DeviceName, sizeof(DeviceName), Buffer, BufferLength, ReturnedLength);
        break;
    case BatteryManufactureName:
        status = CopyOut(ManufacturerName, sizeof(ManufacturerName), Buffer, BufferLength, ReturnedLength);
        break;
    case BatteryUniqueID:
    case BatterySerialNumber:
        // No serial number in the gauge; the tag changes when the battery is
        // reconnected (BATFAIL), which is all Windows needs.
        status = RtlStringCchPrintfW(text, ARRAYSIZE(text), L"%s%u", UniqueIdPrefix, BatteryTag);
        if (NT_SUCCESS(status)) status = RtlStringCchLengthW(text, ARRAYSIZE(text), &len);
        if (NT_SUCCESS(status))
            status = CopyOut(text, (ULONG)((len + 1) * sizeof(WCHAR)), Buffer, BufferLength, ReturnedLength);
        break;
    case BatteryManufactureDate:
    case BatteryGranularityInformation:
    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }
out:
    WdfWaitLockRelease(ctx->StateLock);
    return status;
}

_Use_decl_annotations_
NTSTATUS BtSetInformation(PVOID Context, ULONG BatteryTag, BATTERY_SET_INFORMATION_LEVEL Level, PVOID Buffer)
{
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(BatteryTag);
    UNREFERENCED_PARAMETER(Level);
    UNREFERENCED_PARAMETER(Buffer);
    PAGED_CODE();
    // Charger control / critical bias are not supported: the charger is not
    // reachable from the CM5, and nothing is ever written to the gauge.
    return STATUS_NOT_SUPPORTED;
}

_Use_decl_annotations_
NTSTATUS BtQueryStatus(PVOID Context, ULONG BatteryTag, PBATTERY_STATUS BatteryStatus)
{
    PDEVICE_CONTEXT ctx = Context;
    NTSTATUS status = STATUS_SUCCESS;
    PAGED_CODE();
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    if (BatteryTag != ctx->St.Tag || BatteryTag == BATTERY_TAG_INVALID) status = STATUS_NO_SUCH_DEVICE;
    else *BatteryStatus = ctx->St.Status;
    WdfWaitLockRelease(ctx->StateLock);
    return status;
}

_Use_decl_annotations_
NTSTATUS BtSetStatusNotify(PVOID Context, ULONG BatteryTag, PBATTERY_NOTIFY BatteryNotify)
{
    PDEVICE_CONTEXT ctx = Context;
    NTSTATUS status = STATUS_SUCCESS;
    PAGED_CODE();
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    if (BatteryTag != ctx->St.Tag || BatteryTag == BATTERY_TAG_INVALID) {
        status = STATUS_NO_SUCH_DEVICE;
    } else {
        // Only PowerState, LowCapacity and HighCapacity are used, which exist
        // in every BATTERY_NOTIFY version.
        ctx->St.Notify.PowerState = BatteryNotify->PowerState;
        ctx->St.Notify.LowCapacity = BatteryNotify->LowCapacity;
        ctx->St.Notify.HighCapacity = BatteryNotify->HighCapacity;
        ctx->St.NotifySet = TRUE;
    }
    WdfWaitLockRelease(ctx->StateLock);
    return status;
}

_Use_decl_annotations_
NTSTATUS BtDisableStatusNotify(PVOID Context)
{
    PDEVICE_CONTEXT ctx = Context;
    PAGED_CODE();
    WdfWaitLockAcquire(ctx->StateLock, NULL);
    ctx->St.NotifySet = FALSE;
    WdfWaitLockRelease(ctx->StateLock);
    return STATUS_SUCCESS;
}

// ---------------------------------------------------------------- class glue

NTSTATUS BattClassInit(PDEVICE_CONTEXT Ctx)
{
    BATTERY_MINIPORT_INFO_V1_1 mi;
    NTSTATUS status;
    RtlZeroMemory(&mi, sizeof(mi));
    mi.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
    mi.MinorVersion = BATTERY_CLASS_MINOR_VERSION_1;
    mi.Context = Ctx;
    mi.QueryTag = BtQueryTag;
    mi.QueryInformation = BtQueryInformation;
    mi.SetInformation = BtSetInformation;
    mi.QueryStatus = BtQueryStatus;
    mi.SetStatusNotify = BtSetStatusNotify;
    mi.DisableStatusNotify = BtDisableStatusNotify;
    mi.Pdo = WdfDeviceWdmGetPhysicalDevice(Ctx->Device);
    mi.DeviceName = NULL;
    mi.Fdo = WdfDeviceWdmGetDeviceObject(Ctx->Device);

    WdfWaitLockAcquire(Ctx->ClassLock, NULL);
    status = BatteryClassInitializeDevice((PBATTERY_MINIPORT_INFO)&mi, &Ctx->ClassHandle);
    if (!NT_SUCCESS(status)) Ctx->ClassHandle = NULL;
    WdfWaitLockRelease(Ctx->ClassLock);
    if (!NT_SUCCESS(status)) return status;

    // WMI (battery static/status data blocks) is served by battc through WDM.
    RtlZeroMemory(&Ctx->WmiLib, sizeof(Ctx->WmiLib));
    Ctx->WmiLib.QueryWmiRegInfo = BtQueryWmiRegInfo;
    Ctx->WmiLib.QueryWmiDataBlock = BtQueryWmiDataBlock;
    (void)IoWMIRegistrationControl(WdfDeviceWdmGetDeviceObject(Ctx->Device), WMIREG_ACTION_REGISTER);   // non-fatal
    return STATUS_SUCCESS;
}

VOID BattClassUnload(PDEVICE_CONTEXT Ctx)
{
    BOOLEAN had;
    WdfWaitLockAcquire(Ctx->ClassLock, NULL);
    had = Ctx->ClassHandle != NULL;
    WdfWaitLockRelease(Ctx->ClassLock);
    if (had) (void)IoWMIRegistrationControl(WdfDeviceWdmGetDeviceObject(Ctx->Device), WMIREG_ACTION_DEREGISTER);
    WdfWaitLockAcquire(Ctx->ClassLock, NULL);
    if (Ctx->ClassHandle) {
        (void)BatteryClassUnload(Ctx->ClassHandle);
        Ctx->ClassHandle = NULL;
    }
    WdfWaitLockRelease(Ctx->ClassLock);
}

_Use_decl_annotations_
NTSTATUS BtPreprocessDeviceControl(WDFDEVICE Device, PIRP Irp)
{
    PDEVICE_CONTEXT ctx = BtGetContext(Device);
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    // Battery IOCTLs arrive at PASSIVE_LEVEL (battery stack requirement).
    WdfWaitLockAcquire(ctx->ClassLock, NULL);
    if (ctx->ClassHandle) status = BatteryClassIoctl(ctx->ClassHandle, Irp);
    WdfWaitLockRelease(ctx->ClassLock);
    if (status == STATUS_NOT_SUPPORTED) {
        IoSkipCurrentIrpStackLocation(Irp);
        status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS BtPreprocessSystemControl(WDFDEVICE Device, PIRP Irp)
{
    PDEVICE_CONTEXT ctx = BtGetContext(Device);
    SYSCTL_IRP_DISPOSITION disposition = IrpForward;
    NTSTATUS status = STATUS_NOT_IMPLEMENTED;
    WdfWaitLockAcquire(ctx->ClassLock, NULL);
    if (ctx->ClassHandle)
        status = BatteryClassSystemControl(ctx->ClassHandle, &ctx->WmiLib, WdfDeviceWdmGetDeviceObject(Device), Irp,
                                           &disposition);
    WdfWaitLockRelease(ctx->ClassLock);
    switch (disposition) {
    case IrpProcessed:
        break;
    case IrpNotCompleted:
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        break;
    case IrpForward:
    case IrpNotWmi:
    default:
        IoSkipCurrentIrpStackLocation(Irp);
        status = WdfDeviceWdmDispatchPreprocessedIrp(Device, Irp);
        break;
    }
    return status;
}

_Use_decl_annotations_
NTSTATUS BtQueryWmiRegInfo(PDEVICE_OBJECT DeviceObject, PULONG RegFlags, PUNICODE_STRING InstanceName,
                           PUNICODE_STRING *RegistryPath, PUNICODE_STRING MofResourceName, PDEVICE_OBJECT *Pdo)
{
    WDFDEVICE device = WdfWdmDeviceGetWdfDeviceHandle(DeviceObject);
    PDEVICE_CONTEXT ctx = BtGetContext(device);
    UNREFERENCED_PARAMETER(InstanceName);
    UNREFERENCED_PARAMETER(MofResourceName);
    *RegFlags = WMIREG_FLAG_INSTANCE_PDO;
    *RegistryPath = &ctx->RegistryPath;
    *Pdo = WdfDeviceWdmGetPhysicalDevice(device);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS BtQueryWmiDataBlock(PDEVICE_OBJECT DeviceObject, PIRP Irp, ULONG GuidIndex, ULONG InstanceIndex,
                             ULONG InstanceCount, PULONG InstanceLengthArray, ULONG BufferAvail, PUCHAR Buffer)
{
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(InstanceIndex);
    UNREFERENCED_PARAMETER(InstanceCount);
    if (!InstanceLengthArray) return STATUS_BUFFER_TOO_SMALL;
    ctx = BtGetContext(WdfWdmDeviceGetWdfDeviceHandle(DeviceObject));
    status = BatteryClassQueryWmiDataBlock(ctx->ClassHandle, DeviceObject, Irp, GuidIndex, InstanceLengthArray,
                                           BufferAvail, Buffer);
    if (status == STATUS_WMI_GUID_NOT_FOUND)
        status = WmiCompleteRequest(DeviceObject, Irp, STATUS_WMI_GUID_NOT_FOUND, 0, IO_NO_INCREMENT);
    return status;
}
