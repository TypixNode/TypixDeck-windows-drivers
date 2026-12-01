// SPDX-License-Identifier: MIT
// GT911 touch: device lifetime, chip probe, report thread, diagnostics.
//
// Two transports, chosen from the device's resources:
//  * an I2C connection resource (ACPI node with I2cSerialBusV2 [+ GpioInt]) -> SPB
//  * none (root-enumerated device)                                          -> bit-banged
//    I2C on RP1 GPIO10/11, polling (see rp1i2c.c)
// Diagnostics go to HKLM\SYSTEM\CurrentControlSet\Services\Gt911Touch\Parameters
// (values named Diag*) and, if LogContacts = 1, contact reports to LogPath.
#include "gt911.h"

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD GtEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE GtEvtPrepareHardware;
EVT_WDF_DEVICE_SELF_MANAGED_IO_INIT GtEvtSelfManagedIoInit;
EVT_WDF_DEVICE_SELF_MANAGED_IO_RESTART GtEvtSelfManagedIoRestart;
EVT_WDF_DEVICE_SELF_MANAGED_IO_SUSPEND GtEvtSelfManagedIoSuspend;
EVT_WDF_DEVICE_SELF_MANAGED_IO_CLEANUP GtEvtSelfManagedIoCleanup;
KSTART_ROUTINE GtThread;
EXT_CALLBACK GtTimerCallback;

// Crash guard (registry value StartGuard = number of consecutive starts that
// touched hardware and did not reach GT_GUARD_CLEAR_SECONDS):
//   0, 1  start normally; write StartGuard + 1 before touching hardware,
//         write 0 once the start has run GT_GUARD_CLEAR_SECONDS (or the
//         transport/probe failed cleanly, or the device stopped cleanly).
//   >= 2  safe mode for this boot: no hardware access. After
//         GT_GUARD_CLEAR_SECONDS (or a clean stop) write 1, so the next boot
//         retries the hardware once; if that retry also dies the value is 2
//         again and the boot after it is safe again.
// One unrelated crash (another driver, power loss) therefore costs nothing;
// two in a row cost one boot without touch, never more.
#define GT_GUARD_CLEAR_SECONDS 30
#define GT_GUARD_SAFE_MODE 2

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

VOID GtDiagULong(PDEVICE_CONTEXT Ctx, PCWSTR Name, ULONG Value)
{
    WDFKEY key;
    UNICODE_STRING n;
    UNREFERENCED_PARAMETER(Ctx);
    if (!NT_SUCCESS(OpenParams(&key))) return;
    RtlInitUnicodeString(&n, Name);
    (void)WdfRegistryAssignULong(key, &n, Value);
    WdfRegistryClose(key);
}

VOID GtDiagString(PDEVICE_CONTEXT Ctx, PCWSTR Name, PCWSTR Value)
{
    WDFKEY key;
    UNICODE_STRING n, v;
    UNREFERENCED_PARAMETER(Ctx);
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

// The armed start has proved itself (ran GT_GUARD_CLEAR_SECONDS, failed cleanly
// or stopped cleanly): store the value chosen at start (0 after a hardware
// start, 1 after a safe-mode boot).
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
        GtDiagString(Ctx, L"DiagState", text);
    }
}

static VOID ReadConfig(PDEVICE_CONTEXT Ctx)
{
    GT_CONFIG *c = &Ctx->Cfg;
    WDFKEY key;
    RtlZeroMemory(c, sizeof(*c));
    c->Bar1High = 0x1f;
    c->HalfPeriodUs = 2;
    c->PollIntervalMs = 10;
    c->IdlePollIntervalMs = 20;
    c->PhysWidth = 644;   // HD317001C40: 3.17" 4:3 -> 64.4 x 48.3 mm
    c->PhysHeight = 483;
    c->LogContacts = 0;   // off by default; set LogContacts = 1 to record contact reports
    RtlStringCchCopyW(c->LogPath, ARRAYSIZE(c->LogPath), L"\\??\\C:\\ProgramData\\Gt911Touch\\contacts.log");
    if (!NT_SUCCESS(OpenParams(&key))) return;
    c->Disable = QueryULong(key, L"Disable", 0);
    c->Bar1High = QueryULong(key, L"Rp1Bar1High", c->Bar1High);
    c->Bar1Low = QueryULong(key, L"Rp1Bar1Low", c->Bar1Low);
    c->I2cAddress = QueryULong(key, L"I2cAddress", 0);
    c->HalfPeriodUs = QueryULong(key, L"HalfPeriodUs", c->HalfPeriodUs);
    c->PollIntervalMs = QueryULong(key, L"PollIntervalMs", c->PollIntervalMs);
    c->IdlePollIntervalMs = QueryULong(key, L"IdlePollIntervalMs", c->IdlePollIntervalMs);
    c->SwapXY = QueryULong(key, L"SwapXY", 0);
    c->InvertX = QueryULong(key, L"InvertX", 0);
    c->InvertY = QueryULong(key, L"InvertY", 0);
    c->PhysWidth = QueryULong(key, L"PhysWidthTenthMm", c->PhysWidth);
    c->PhysHeight = QueryULong(key, L"PhysHeightTenthMm", c->PhysHeight);
    c->LogContacts = QueryULong(key, L"LogContacts", c->LogContacts);
    c->ForcePinClaim = QueryULong(key, L"ForcePinClaim", 0);
    {
        UNICODE_STRING n, v;
        RtlInitUnicodeString(&n, L"LogPath");
        v.Buffer = c->LogPath;
        v.Length = 0;
        v.MaximumLength = (USHORT)(sizeof(c->LogPath) - sizeof(WCHAR));
        if (NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &n, NULL, &v))) c->LogPath[v.Length / sizeof(WCHAR)] = 0;
    }
    WdfRegistryClose(key);
    if (c->HalfPeriodUs < 1) c->HalfPeriodUs = 1;
    if (c->HalfPeriodUs > 50) c->HalfPeriodUs = 50;
    if (c->PollIntervalMs < 4) c->PollIntervalMs = 4;
    if (c->PollIntervalMs > 100) c->PollIntervalMs = 100;
    if (c->IdlePollIntervalMs < c->PollIntervalMs) c->IdlePollIntervalMs = c->PollIntervalMs;
    if (c->IdlePollIntervalMs > 200) c->IdlePollIntervalMs = 200;
    if (!c->PhysWidth || c->PhysWidth > 0x7fff) c->PhysWidth = 644;
    if (!c->PhysHeight || c->PhysHeight > 0x7fff) c->PhysHeight = 483;
}

// ---------------------------------------------------------------- log file

// Creates the log file's parent directory if it is missing (one level only, e.g.
// C:\ProgramData\Gt911Touch); deeper missing directories make LogOpen fail,
// which only disables logging. Result in DiagLogStatus.
static VOID LogCreateParent(PCWSTR File)
{
    WCHAR dir[RTL_FIELD_SIZE(GT_CONFIG, LogPath) / sizeof(WCHAR)];
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE h;
    size_t len, i;
    if (!NT_SUCCESS(RtlStringCchCopyW(dir, ARRAYSIZE(dir), File))) return;
    if (!NT_SUCCESS(RtlStringCchLengthW(dir, ARRAYSIZE(dir), &len))) return;
    for (i = len; i > 0 && dir[i - 1] != L'\\'; i--) { }
    if (i < 2 || dir[i - 2] == L':') return;   // no directory part, or a drive root
    dir[i - 1] = 0;
    RtlInitUnicodeString(&path, dir);
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(ZwCreateFile(&h, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN_IF,
                                FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0)))
        ZwClose(h);
}

static VOID LogOpen(PDEVICE_CONTEXT Ctx)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    NTSTATUS status;
    if (!Ctx->Cfg.LogContacts || Ctx->LogFile) return;
    LogCreateParent(Ctx->Cfg.LogPath);
    RtlInitUnicodeString(&path, Ctx->Cfg.LogPath);
    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&Ctx->LogFile, FILE_APPEND_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(status)) Ctx->LogFile = NULL;   // logging stays off, the driver keeps working
    GtDiagULong(Ctx, L"DiagLogStatus", (ULONG)status);
}

static VOID LogClose(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->LogFile) { ZwClose(Ctx->LogFile); Ctx->LogFile = NULL; }
}

VOID GtLog(PDEVICE_CONTEXT Ctx, PCSTR Format, ...)
{
    CHAR line[512];
    size_t len;
    va_list ap;
    IO_STATUS_BLOCK iosb;
    LARGE_INTEGER now;
    if (!Ctx->LogFile || Ctx->LogBytes > 4 * 1024 * 1024 || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    KeQuerySystemTimePrecise(&now);
    RtlStringCbPrintfA(line, sizeof(line), "%I64d ", (now.QuadPart - Ctx->StartTime.QuadPart) / 10000);
    if (!NT_SUCCESS(RtlStringCbLengthA(line, sizeof(line), &len))) return;
    va_start(ap, Format);
    RtlStringCbVPrintfA(line + len, sizeof(line) - len - 2, Format, ap);
    va_end(ap);
    RtlStringCbCatA(line, sizeof(line), "\r\n");
    if (!NT_SUCCESS(RtlStringCbLengthA(line, sizeof(line), &len))) return;
    if (NT_SUCCESS(ZwWriteFile(Ctx->LogFile, NULL, NULL, NULL, &iosb, line, (ULONG)len, NULL, NULL)))
        Ctx->LogBytes += (ULONG)len;
}

// ---------------------------------------------------------------- chip access

static NTSTATUS GtRead(PDEVICE_CONTEXT Ctx, USHORT Reg, PUCHAR Buf, ULONG Len)
{
    UCHAR r[2] = { (UCHAR)(Reg >> 8), (UCHAR)Reg };
    LARGE_INTEGER t0, t1, f;
    NTSTATUS status;
    t0 = KeQueryPerformanceCounter(&f);
    if (Ctx->Backend == GtBackendRp1Gpio) status = Rp1Transfer(Ctx, Ctx->Addr, r, 2, Buf, Len);
    else if (Ctx->Backend == GtBackendSpb) status = SpbTransfer(Ctx, r, 2, Buf, Len);
    else status = STATUS_DEVICE_NOT_READY;
    t1 = KeQueryPerformanceCounter(NULL);
    Ctx->LastXferUs = (ULONG)((t1.QuadPart - t0.QuadPart) * 1000000 / (f.QuadPart ? f.QuadPart : 1));
    if (Ctx->LastXferUs > Ctx->MaxXferUs) Ctx->MaxXferUs = Ctx->LastXferUs;
    return status;
}

static NTSTATUS GtWrite8(PDEVICE_CONTEXT Ctx, USHORT Reg, UCHAR Value)
{
    UCHAR w[3] = { (UCHAR)(Reg >> 8), (UCHAR)Reg, Value };
    if (Ctx->Backend == GtBackendRp1Gpio) return Rp1Transfer(Ctx, Ctx->Addr, w, 3, NULL, 0);
    if (Ctx->Backend == GtBackendSpb) return SpbTransfer(Ctx, w, 3, NULL, 0);
    return STATUS_DEVICE_NOT_READY;
}

static NTSTATUS GtProbe(PDEVICE_CONTEXT Ctx)
{
    UCHAR id[11], cfgv = 0, touchNum = 0, sw1 = 0, st = 0;
    WCHAR text[64];
    NTSTATUS status;

    if (Ctx->Backend == GtBackendRp1Gpio) {
        BOOLEAN a5d = Rp1Probe(Ctx, 0x5d), a14 = Rp1Probe(Ctx, 0x14);
        GtDiagULong(Ctx, L"DiagAck5D", a5d);
        GtDiagULong(Ctx, L"DiagAck14", a14);
        if (Ctx->Cfg.I2cAddress) Ctx->Addr = (UCHAR)Ctx->Cfg.I2cAddress;
        else Ctx->Addr = a5d ? 0x5d : a14 ? 0x14 : 0;
        if (!Ctx->Addr) {
            Rp1WritePinDiag(Ctx, L"DiagNoAck");
            GtDiagString(Ctx, L"DiagState", L"no ACK at 0x5D or 0x14 (see DiagNoAck* pin state)");
            return STATUS_NO_SUCH_DEVICE;
        }
    }
    GtDiagULong(Ctx, L"DiagAddr", Ctx->Addr);

    status = GtRead(Ctx, GT_REG_PRODUCT_ID, id, sizeof(id));
    GtDiagULong(Ctx, L"DiagIdReadStatus", (ULONG)status);
    if (!NT_SUCCESS(status)) {
        GtDiagString(Ctx, L"DiagState", L"address ACKed but register read failed");
        return status;
    }
    RtlStringCchPrintfW(text, ARRAYSIZE(text), L"%c%c%c%c",
                        id[0] >= 0x20 && id[0] < 0x7f ? id[0] : '?', id[1] >= 0x20 && id[1] < 0x7f ? id[1] : '?',
                        id[2] >= 0x20 && id[2] < 0x7f ? id[2] : '?', id[3] >= 0x20 && id[3] < 0x7f ? id[3] : ' ');
    GtDiagString(Ctx, L"DiagProductId", text);
    GtDiagULong(Ctx, L"DiagFwVersion", id[4] | (id[5] << 8));
    Ctx->ResX = (USHORT)(id[6] | (id[7] << 8));
    Ctx->ResY = (USHORT)(id[8] | (id[9] << 8));
    GtDiagULong(Ctx, L"DiagResX", Ctx->ResX);
    GtDiagULong(Ctx, L"DiagResY", Ctx->ResY);
    GtDiagULong(Ctx, L"DiagSensorId", id[10]);
    if (NT_SUCCESS(GtRead(Ctx, GT_REG_CONFIG_VERSION, &cfgv, 1))) GtDiagULong(Ctx, L"DiagConfigVersion", cfgv);
    if (NT_SUCCESS(GtRead(Ctx, GT_REG_TOUCH_NUMBER, &touchNum, 1))) GtDiagULong(Ctx, L"DiagTouchNumber", touchNum);
    if (NT_SUCCESS(GtRead(Ctx, GT_REG_MODULE_SWITCH1, &sw1, 1))) GtDiagULong(Ctx, L"DiagModuleSwitch1", sw1);
    if (NT_SUCCESS(GtRead(Ctx, GT_REG_STATUS, &st, 1))) GtDiagULong(Ctx, L"DiagStatus814E", st);
    GtDiagULong(Ctx, L"DiagXferUs", Ctx->LastXferUs);
    {
        CHAR a[5];
        ULONG k;
        for (k = 0; k < 4; ++k) a[k] = (CHAR)text[k];
        a[4] = 0;
        GtLog(Ctx, "probe addr=0x%02X id=%s fw=0x%04X res=%ux%u sensor=0x%02X cfgver=0x%02X touchnum=0x%02X sw1=0x%02X 814E=0x%02X xfer_us=%u",
              Ctx->Addr, a, id[4] | (id[5] << 8), Ctx->ResX, Ctx->ResY, id[10], cfgv, touchNum, sw1, st, Ctx->LastXferUs);
    }

    if (id[0] != '9' || id[1] != '1' || id[2] != '1') {
        GtDiagString(Ctx, L"DiagState", L"device answered but product id is not 911");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (id[10] == 0xff || !Ctx->ResX || !Ctx->ResY) {
        // Firmware came up in the abnormal state (INT high during reset). The
        // reset line is owned by the ESP32 co-processor; we do not reset here.
        GtDiagString(Ctx, L"DiagState", L"GT911 in abnormal state (Sensor_ID 0xFF or resolution 0); needs ESP32-side reset");
        Ctx->ChipOk = TRUE;   // still expose the device; reports will come if it recovers
        return STATUS_SUCCESS;
    }
    Ctx->ChipOk = TRUE;
    GtDiagString(Ctx, L"DiagState", L"GT911 OK");
    return STATUS_SUCCESS;
}

// ---------------------------------------------------------------- polling

static USHORT Scale(ULONG v, ULONG res, ULONG max)
{
    if (res < 2) res = max + 1;
    if (v >= res) v = res - 1;
    return (USHORT)((v * max + (res - 1) / 2) / (res - 1));
}

static VOID GtPoll(PDEVICE_CONTEXT Ctx)
{
    UCHAR st, pts[GT_POINT_SIZE * GT_MAX_CONTACTS];
    GT_CONTACT down[GT_MAX_CONTACTS];
    ULONG n, i;
    NTSTATUS status;
    CHAR line[320];

    Ctx->Polls++;
    status = GtRead(Ctx, GT_REG_STATUS, &st, 1);
    if (!NT_SUCCESS(status)) goto error;
    if (!(st & 0x80)) return;
    n = st & 0x0f;
    if (n > GT_MAX_CONTACTS) n = GT_MAX_CONTACTS;
    if (n) {
        status = GtRead(Ctx, GT_REG_POINTS, pts, n * GT_POINT_SIZE);
        if (!NT_SUCCESS(status)) goto error;
    }
    status = GtWrite8(Ctx, GT_REG_STATUS, 0);
    if (!NT_SUCCESS(status)) goto error;
    Ctx->ConsecutiveErrors = 0;

    line[0] = 0;
    for (i = 0; i < n; ++i) {
        PUCHAR p = pts + i * GT_POINT_SIZE;
        ULONG x = p[1] | (p[2] << 8), y = p[3] | (p[4] << 8);
        ULONG rx = Ctx->ResX ? Ctx->ResX : 1024, ry = Ctx->ResY ? Ctx->ResY : 768;
        down[i].Id = p[0] & 0x0f;
        down[i].RawX = (USHORT)x;
        down[i].RawY = (USHORT)y;
        if (Ctx->Cfg.SwapXY) { ULONG t = x; x = y; y = t; t = rx; rx = ry; ry = t; }
        if (Ctx->Cfg.InvertX) x = (x < rx) ? rx - 1 - x : 0;
        if (Ctx->Cfg.InvertY) y = (y < ry) ? ry - 1 - y : 0;
        down[i].X = Scale(x, rx, GT_HID_MAX_X);
        down[i].Y = Scale(y, ry, GT_HID_MAX_Y);
        if (Ctx->LogFile) {
            size_t len;
            if (NT_SUCCESS(RtlStringCbLengthA(line, sizeof(line), &len)))
                RtlStringCbPrintfA(line + len, sizeof(line) - len, " id%u raw=%u,%u hid=%u,%u",
                                   down[i].Id, down[i].RawX, down[i].RawY, down[i].X, down[i].Y);
        }
    }
    if (n || Ctx->PrevCount) {
        HidSubmit(Ctx, down, n);
        GtLog(Ctx, "st=0x%02X n=%u%s%s", st, n, line, n ? "" : " up");
    }
    RtlCopyMemory(Ctx->Prev, down, n * sizeof(GT_CONTACT));
    Ctx->PrevCount = n;
    return;

error:
    Ctx->I2cErrors++;
    if (++Ctx->ConsecutiveErrors == 20) {
        GtLog(Ctx, "20 consecutive I2C errors, last status 0x%08X", status);
        GtDiagULong(Ctx, L"DiagLastError", (ULONG)status);
        if (Ctx->Backend == GtBackendRp1Gpio) Rp1WritePinDiag(Ctx, L"DiagErr");
        if (Ctx->PrevCount) { HidSubmit(Ctx, NULL, 0); Ctx->PrevCount = 0; }
    }
}

_Use_decl_annotations_
VOID GtTimerCallback(PEX_TIMER Timer, PVOID Context)
{
    UNREFERENCED_PARAMETER(Timer);
    if (Context) KeSetEvent(&((PDEVICE_CONTEXT)Context)->TickEvent, IO_NO_INCREMENT, FALSE);
}

_Use_decl_annotations_
VOID GtThread(PVOID Context)
{
    PDEVICE_CONTEXT ctx = Context;
    PVOID objs[2] = { &ctx->StopEvent, &ctx->TickEvent };
    LARGE_INTEGER now;
    BOOLEAN useTimer = ctx->Backend != GtBackendSpb || !ctx->Spb.Interrupt;
    LARGE_INTEGER timeout;

    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    timeout.QuadPart = -100 * 10000LL;   // interrupt mode: safety poll every 100 ms
    for (;;) {
        NTSTATUS w;
        if (useTimer) {
            LONGLONG ms = ctx->PrevCount ? ctx->Cfg.PollIntervalMs : ctx->Cfg.IdlePollIntervalMs;
            if (ctx->Timer) ExSetTimer(ctx->Timer, -ms * 10000, 0, NULL);
            else timeout.QuadPart = -ms * 10000;   // no high-resolution timer: tick-granular wait
        }
        w = KeWaitForMultipleObjects(2, objs, WaitAny, Executive, KernelMode, FALSE,
                                     (useTimer && ctx->Timer) ? NULL : &timeout, NULL);
        if (w == STATUS_WAIT_0) break;
        if (ctx->ChipOk) GtPoll(ctx);

        KeQuerySystemTimePrecise(&now);
        if (ctx->GuardArmed && now.QuadPart - ctx->StartTime.QuadPart > GT_GUARD_CLEAR_SECONDS * 10000000LL)
            GuardComplete(ctx);
        if (!ctx->ChipOk && !ctx->GuardArmed) break;   // safe mode: the timer was the only job
        if (now.QuadPart - ctx->LastDiagFlush > 2 * 10000000LL) {
            ctx->LastDiagFlush = now.QuadPart;
            GtDiagULong(ctx, L"DiagPolls", ctx->Polls);
            GtDiagULong(ctx, L"DiagReports", ctx->Reports);
            GtDiagULong(ctx, L"DiagI2cErrors", ctx->I2cErrors);
            GtDiagULong(ctx, L"DiagXferUs", ctx->LastXferUs);
            GtDiagULong(ctx, L"DiagMaxXferUs", ctx->MaxXferUs);
        }
    }
    if (ctx->Timer) ExCancelTimer(ctx->Timer, NULL);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS ThreadStart(PDEVICE_CONTEXT Ctx)
{
    HANDLE h;
    NTSTATUS status;
    if (Ctx->Thread) return STATUS_SUCCESS;
    KeClearEvent(&Ctx->StopEvent);
    if (!Ctx->Timer) Ctx->Timer = ExAllocateTimer(GtTimerCallback, Ctx, EX_TIMER_HIGH_RESOLUTION);
    status = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, GtThread, Ctx);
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
    if (Ctx->Timer) { ExDeleteTimer(Ctx->Timer, TRUE, TRUE, NULL); Ctx->Timer = NULL; }
}

// ---------------------------------------------------------------- PnP

_Use_decl_annotations_
NTSTATUS GtEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    PDEVICE_CONTEXT ctx = GtGetContext(Device);
    NTSTATUS status = SpbPrepare(ctx, Raw, Translated);
    if (!NT_SUCCESS(status)) return status;
    ctx->Backend = ctx->Spb.HasConnection ? GtBackendSpb : GtBackendRp1Gpio;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GtEvtSelfManagedIoInit(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = GtGetContext(Device);
    NTSTATUS status;
    WDFKEY key;

    KeQuerySystemTimePrecise(&ctx->StartTime);
    GtDiagULong(ctx, L"DiagBackend", ctx->Backend);
    GtDiagString(ctx, L"DiagState", L"starting");
    if (ctx->Cfg.Disable) { GtDiagString(ctx, L"DiagState", L"disabled by registry (Disable=1)"); return STATUS_SUCCESS; }

    // Crash guard (see GT_GUARD_SAFE_MODE at the top of this file).
    ctx->GuardAtStart = 0;
    if (NT_SUCCESS(OpenParams(&key))) {
        ctx->GuardAtStart = QueryULong(key, L"StartGuard", 0);
        WdfRegistryClose(key);
    }
    GtDiagULong(ctx, L"DiagStartGuardAtStart", ctx->GuardAtStart);
    if (ctx->GuardAtStart >= GT_GUARD_SAFE_MODE) {
        WCHAR text[160];
        WDFKEY dk;
        ULONG boots = 0;
        if (NT_SUCCESS(OpenParams(&dk))) { boots = QueryULong(dk, L"DiagSafeModeBoots", 0); WdfRegistryClose(dk); }
        GtDiagULong(ctx, L"DiagSafeModeBoots", boots + 1);
        RtlStringCchPrintfW(text, ARRAYSIZE(text),
                            L"safe mode this boot after %u incomplete starts; hardware not touched; "
                            L"will retry next boot (after %u s)", ctx->GuardAtStart, GT_GUARD_CLEAR_SECONDS);
        GtDiagString(ctx, L"DiagState", text);
        // No hardware access. The thread only runs the guard timer (ChipOk stays FALSE).
        ctx->SafeMode = TRUE;
        ctx->GuardClearValue = GT_GUARD_SAFE_MODE - 1;
        ctx->GuardArmed = TRUE;
        status = ThreadStart(ctx);
        GtDiagULong(ctx, L"DiagThreadStatus", (ULONG)status);
        if (!NT_SUCCESS(status)) GuardComplete(ctx);   // no timer: do not stay stuck in safe mode
        return STATUS_SUCCESS;
    }
    if (ctx->GuardAtStart)
        GtDiagString(ctx, L"DiagState", L"starting (previous start did not complete; one more incomplete start enables safe mode)");
    SetGuard(ctx->GuardAtStart + 1);
    ctx->GuardClearValue = 0;
    ctx->GuardArmed = TRUE;

    LogOpen(ctx);
    GtLog(ctx, "start backend=%u half_us=%u poll_ms=%u/%u swap=%u invx=%u invy=%u",
          ctx->Backend, ctx->Cfg.HalfPeriodUs, ctx->Cfg.PollIntervalMs, ctx->Cfg.IdlePollIntervalMs,
          ctx->Cfg.SwapXY, ctx->Cfg.InvertX, ctx->Cfg.InvertY);

    status = ctx->Backend == GtBackendSpb ? SpbOpen(ctx) : Rp1Open(ctx);
    GtDiagULong(ctx, L"DiagOpenStatus", (ULONG)status);
    if (!NT_SUCCESS(status)) {
        GtLog(ctx, "transport open failed 0x%08X", status);
        GuardComplete(ctx);
        return STATUS_SUCCESS;   // stay loaded for diagnostics
    }
    if (ctx->Backend == GtBackendSpb) ctx->Addr = 0;   // address comes from the connection

    status = GtProbe(ctx);
    if (!NT_SUCCESS(status)) {
        GtLog(ctx, "probe failed 0x%08X", status);
        GuardComplete(ctx);
        return STATUS_SUCCESS;
    }
    status = HidStart(ctx);
    GtDiagULong(ctx, L"DiagVhfStatus", (ULONG)status);
    GtLog(ctx, "vhf start 0x%08X, descriptor %u bytes", status, ctx->ReportDescriptorLength);
    status = ThreadStart(ctx);
    GtDiagULong(ctx, L"DiagThreadStatus", (ULONG)status);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GtEvtSelfManagedIoSuspend(WDFDEVICE Device)
{
    ThreadStop(GtGetContext(Device));
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS GtEvtSelfManagedIoRestart(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = GtGetContext(Device);
    if (ctx->ChipOk || ctx->GuardArmed) (void)ThreadStart(ctx);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID GtEvtSelfManagedIoCleanup(WDFDEVICE Device)
{
    PDEVICE_CONTEXT ctx = GtGetContext(Device);
    ThreadStop(ctx);
    HidStop(ctx);
    if (ctx->Backend == GtBackendSpb) SpbClose(ctx);
    else Rp1Close(ctx);
    GtLog(ctx, "stopped");
    LogClose(ctx);
    GuardComplete(ctx);   // clean stop: the start did not crash the machine
    GtDiagString(ctx, L"DiagState", L"stopped");
}

_Use_decl_annotations_
NTSTATUS GtEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDFDEVICE device;
    PDEVICE_CONTEXT ctx;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = GtEvtPrepareHardware;
    pnp.EvtDeviceSelfManagedIoInit = GtEvtSelfManagedIoInit;
    pnp.EvtDeviceSelfManagedIoSuspend = GtEvtSelfManagedIoSuspend;
    pnp.EvtDeviceSelfManagedIoRestart = GtEvtSelfManagedIoRestart;
    pnp.EvtDeviceSelfManagedIoCleanup = GtEvtSelfManagedIoCleanup;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
    status = WdfDeviceCreate(&Init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;
    ctx = GtGetContext(device);
    ctx->Device = device;
    KeInitializeEvent(&ctx->StopEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&ctx->TickEvent, SynchronizationEvent, FALSE);
    ReadConfig(ctx);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, GtEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
