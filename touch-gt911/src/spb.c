// SPDX-License-Identifier: MIT
// SPB (I2C) transport for an ACPI-enumerated GT911 node:
//   I2cSerialBusV2 (0x5D or 0x14, ..., "\\_SB.RP1B.I2C1") + optional GpioInt (GPIO27).
// The interrupt is handled at PASSIVE_LEVEL and only wakes the report thread.
#define RESHUB_USE_HELPER_ROUTINES
#include "gt911.h"
#include <spb.h>
#include <reshub.h>

EVT_WDF_INTERRUPT_ISR GtEvtSpbIsr;

_Use_decl_annotations_
BOOLEAN GtEvtSpbIsr(WDFINTERRUPT Interrupt, ULONG MessageId)
{
    PDEVICE_CONTEXT ctx = GtGetContext(WdfInterruptGetDevice(Interrupt));
    UNREFERENCED_PARAMETER(MessageId);
    KeSetEvent(&ctx->TickEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

NTSTATUS SpbPrepare(PDEVICE_CONTEXT Ctx, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    ULONG i, count = WdfCmResourceListGetCount(Translated);
    NTSTATUS status;
    for (i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(Translated, i);
        if (d->Type == CmResourceTypeConnection &&
            d->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            d->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C && !Ctx->Spb.HasConnection) {
            Ctx->Spb.ConnectionId.LowPart = d->u.Connection.IdLowPart;
            Ctx->Spb.ConnectionId.HighPart = (LONG)d->u.Connection.IdHighPart;
            Ctx->Spb.HasConnection = TRUE;
        } else if (d->Type == CmResourceTypeInterrupt && !Ctx->Spb.Interrupt) {
            WDF_INTERRUPT_CONFIG ic;
            WDF_INTERRUPT_CONFIG_INIT(&ic, GtEvtSpbIsr, NULL);
            ic.PassiveHandling = TRUE;
            ic.InterruptRaw = WdfCmResourceListGetDescriptor(Raw, i);
            ic.InterruptTranslated = d;
            status = WdfInterruptCreate(Ctx->Device, &ic, WDF_NO_OBJECT_ATTRIBUTES, &Ctx->Spb.Interrupt);
            if (!NT_SUCCESS(status)) {
                GtDiagULong(Ctx, L"DiagSpbInterruptStatus", (ULONG)status);
                Ctx->Spb.Interrupt = NULL;   // fall back to polling
            }
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS SpbOpen(PDEVICE_CONTEXT Ctx)
{
    WDF_IO_TARGET_OPEN_PARAMS open;
    NTSTATUS status;
    DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);

    if (!Ctx->Spb.HasConnection) return STATUS_DEVICE_CONFIGURATION_ERROR;
    status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, Ctx->Spb.ConnectionId.LowPart, Ctx->Spb.ConnectionId.HighPart);
    if (!NT_SUCCESS(status)) return status;
    status = WdfIoTargetCreate(Ctx->Device, WDF_NO_OBJECT_ATTRIBUTES, &Ctx->Spb.Target);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, GENERIC_READ | GENERIC_WRITE);
    open.ShareAccess = 0;
    open.CreateDisposition = FILE_OPEN;
    open.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    status = WdfIoTargetOpen(Ctx->Spb.Target, &open);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(Ctx->Spb.Target);
        Ctx->Spb.Target = NULL;
    }
    return status;
}

VOID SpbClose(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->Spb.Target) {
        WdfIoTargetClose(Ctx->Spb.Target);
        WdfObjectDelete(Ctx->Spb.Target);
        Ctx->Spb.Target = NULL;
    }
}

NTSTATUS SpbTransfer(PDEVICE_CONTEXT Ctx, const UCHAR *Write, ULONG WriteLength, PUCHAR Read, ULONG ReadLength)
{
    WDF_MEMORY_DESCRIPTOR mem;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR bytes = 0;

    if (!Ctx->Spb.Target) return STATUS_DEVICE_NOT_READY;
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opt.Timeout = WDF_REL_TIMEOUT_IN_MS(100);

    if (!ReadLength) {
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&mem, (PVOID)Write, WriteLength);
        return WdfIoTargetSendWriteSynchronously(Ctx->Spb.Target, NULL, &mem, NULL, &opt, &bytes);
    } else {
        SPB_TRANSFER_LIST_AND_ENTRIES(2) seq;
        SPB_TRANSFER_LIST_INIT(&seq.List, 2);
        seq.List.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionToDevice, 0, (PVOID)Write, WriteLength);
        // SPB_TRANSFER_LIST_AND_ENTRIES(2) reserves the second entry behind the
        // one-element Transfers[] array (the documented pattern); /analyze
        // cannot see that and reports C6201.
#pragma warning(suppress: 6201)
        seq.List.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
            SpbTransferDirectionFromDevice, 0, Read, ReadLength);
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&mem, &seq, sizeof(seq));
        return WdfIoTargetSendIoctlSynchronously(Ctx->Spb.Target, NULL, IOCTL_SPB_EXECUTE_SEQUENCE,
                                                 &mem, NULL, &opt, &bytes);
    }
}
