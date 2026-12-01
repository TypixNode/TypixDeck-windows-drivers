// SPDX-License-Identifier: MIT
// HID touch screen (Digitizer page 0x0D, usage 0x04) through the Virtual HID
// Framework. Parallel/hybrid reporting: 5 finger collections per report, the
// first report of a frame carries the total contact count.
#include "gt911.h"

EVT_VHF_ASYNC_OPERATION GtEvtVhfGetFeature;

typedef struct _DESC {
    PUCHAR Buf;
    USHORT Len, Max;
} DESC;

static VOID Put(DESC *d, const UCHAR *bytes, USHORT n)
{
    if (d->Len + n > d->Max) { d->Len = d->Max + 1; return; }
    RtlCopyMemory(d->Buf + d->Len, bytes, n);
    d->Len = (USHORT)(d->Len + n);
}
#define PUT(d, ...) do { static const UCHAR b_[] = { __VA_ARGS__ }; Put((d), b_, (USHORT)sizeof(b_)); } while (0)
static VOID Put16(DESC *d, UCHAR item, ULONG v)
{
    UCHAR b[3] = { item, (UCHAR)(v & 0xff), (UCHAR)((v >> 8) & 0xff) };
    Put(d, b, 3);
}

VOID HidBuildDescriptor(PDEVICE_CONTEXT Ctx)
{
    DESC d = { Ctx->ReportDescriptor, 0, (USHORT)sizeof(Ctx->ReportDescriptor) };
    ULONG i;

    PUT(&d, 0x05, 0x0D,                 // Usage Page (Digitizer)
            0x09, 0x04,                 // Usage (Touch Screen)
            0xA1, 0x01,                 // Collection (Application)
            0x85, GT_REPORTID_TOUCH);   //   Report ID
    for (i = 0; i < GT_MAX_CONTACTS; ++i) {
        PUT(&d, 0x05, 0x0D,             //   Usage Page (Digitizer)
                0x09, 0x22,             //   Usage (Finger)
                0xA1, 0x02,             //   Collection (Logical)
                0x09, 0x42,             //     Usage (Tip Switch)
                0x09, 0x32,             //     Usage (In Range)
                0x15, 0x00,             //     Logical Minimum (0)
                0x25, 0x01,             //     Logical Maximum (1)
                0x75, 0x01,             //     Report Size (1)
                0x95, 0x02,             //     Report Count (2)
                0x81, 0x02,             //     Input (Data,Var,Abs)
                0x95, 0x06,             //     Report Count (6)
                0x81, 0x03,             //     Input (Const) padding
                0x09, 0x51,             //     Usage (Contact Identifier)
                0x25, 0x0F,             //     Logical Maximum (15)
                0x75, 0x08,             //     Report Size (8)
                0x95, 0x01,             //     Report Count (1)
                0x81, 0x02,             //     Input (Data,Var,Abs)
                0x05, 0x01,             //     Usage Page (Generic Desktop)
                0x75, 0x10,             //     Report Size (16)
                0x55, 0x0E,             //     Unit Exponent (-2)
                0x65, 0x11,             //     Unit (cm, SI linear) -> 0.1 mm
                0x35, 0x00,             //     Physical Minimum (0)
                0x09, 0x30);            //     Usage (X)
        Put16(&d, 0x46, Ctx->Cfg.PhysWidth);   // Physical Maximum
        Put16(&d, 0x26, GT_HID_MAX_X);         // Logical Maximum
        PUT(&d, 0x81, 0x02,             //     Input (Data,Var,Abs)
                0x09, 0x31);            //     Usage (Y)
        Put16(&d, 0x46, Ctx->Cfg.PhysHeight);
        Put16(&d, 0x26, GT_HID_MAX_Y);
        PUT(&d, 0x81, 0x02,             //     Input (Data,Var,Abs)
                0x45, 0x00,             //     Physical Maximum (0)
                0x55, 0x00,             //     Unit Exponent (0)
                0x65, 0x00,             //     Unit (none)
                0xC0);                  //   End Collection
    }
    PUT(&d, 0x05, 0x0D,                 //   Usage Page (Digitizer)
            0x55, 0x0C,                 //   Unit Exponent (-4)
            0x66, 0x01, 0x10,           //   Unit (seconds) -> 100 us
            0x47, 0xFF, 0xFF, 0x00, 0x00, // Physical Maximum (65535)
            0x27, 0xFF, 0xFF, 0x00, 0x00, // Logical Maximum (65535)
            0x75, 0x10,                 //   Report Size (16)
            0x95, 0x01,                 //   Report Count (1)
            0x09, 0x56,                 //   Usage (Scan Time)
            0x81, 0x02,                 //   Input (Data,Var,Abs)
            0x45, 0x00,                 //   Physical Maximum (0)
            0x55, 0x00,                 //   Unit Exponent (0)
            0x65, 0x00,                 //   Unit (none)
            0x09, 0x54,                 //   Usage (Contact Count)
            0x25, 0x7F,                 //   Logical Maximum (127)
            0x75, 0x08,                 //   Report Size (8)
            0x95, 0x01,                 //   Report Count (1)
            0x81, 0x02,                 //   Input (Data,Var,Abs)
            0x85, GT_REPORTID_MAXCOUNT, //   Report ID
            0x09, 0x55,                 //   Usage (Contact Count Maximum)
            0x25, GT_MAX_CONTACTS,      //   Logical Maximum (5)
            0xB1, 0x02,                 //   Feature (Data,Var,Abs)
            0xC0);                      // End Collection
    Ctx->ReportDescriptorLength = d.Len <= d.Max ? d.Len : 0;
}

_Use_decl_annotations_
VOID GtEvtVhfGetFeature(PVOID VhfClientContext, VHFOPERATIONHANDLE VhfOperationHandle,
                        PVOID VhfOperationContext, PHID_XFER_PACKET HidTransferPacket)
{
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    UNREFERENCED_PARAMETER(VhfClientContext);
    UNREFERENCED_PARAMETER(VhfOperationContext);
    if (HidTransferPacket->reportId == GT_REPORTID_MAXCOUNT && HidTransferPacket->reportBufferLen >= 2) {
        HidTransferPacket->reportBuffer[0] = GT_REPORTID_MAXCOUNT;
        HidTransferPacket->reportBuffer[1] = GT_MAX_CONTACTS;
        status = STATUS_SUCCESS;
    }
    VhfAsyncOperationComplete(VhfOperationHandle, status);
}

NTSTATUS HidStart(PDEVICE_CONTEXT Ctx)
{
    VHF_CONFIG cfg;
    NTSTATUS status;
    HidBuildDescriptor(Ctx);
    if (!Ctx->ReportDescriptorLength) return STATUS_BUFFER_OVERFLOW;
    VHF_CONFIG_INIT(&cfg, WdfDeviceWdmGetDeviceObject(Ctx->Device), Ctx->ReportDescriptorLength,
                    Ctx->ReportDescriptor);
    cfg.VhfClientContext = Ctx;
    cfg.EvtVhfAsyncOperationGetFeature = GtEvtVhfGetFeature;
    cfg.VersionNumber = 0x0100;
    status = VhfCreate(&cfg, &Ctx->Vhf);
    if (!NT_SUCCESS(status)) { Ctx->Vhf = NULL; return status; }
    status = VhfStart(Ctx->Vhf);
    if (!NT_SUCCESS(status)) { VhfDelete(Ctx->Vhf, TRUE); Ctx->Vhf = NULL; }
    return status;
}

VOID HidStop(PDEVICE_CONTEXT Ctx)
{
    if (Ctx->Vhf) { VhfDelete(Ctx->Vhf, TRUE); Ctx->Vhf = NULL; }
}

static BOOLEAN Contains(const GT_CONTACT *list, ULONG n, UCHAR id)
{
    ULONG i;
    for (i = 0; i < n; ++i) if (list[i].Id == id) return TRUE;
    return FALSE;
}

// Down = contacts currently touching. Contacts present in the previous frame
// but not now are sent once more with tip/in-range cleared.
VOID HidSubmit(PDEVICE_CONTEXT Ctx, const GT_CONTACT *Down, ULONG DownCount)
{
    GT_CONTACT all[2 * GT_MAX_CONTACTS];
    UCHAR flags[2 * GT_MAX_CONTACTS];
    ULONG n = 0, i, sent;
    USHORT scan = (USHORT)((KeQueryInterruptTime() / 1000) & 0xffff);

    for (i = 0; i < DownCount && n < 2 * GT_MAX_CONTACTS; ++i) { all[n] = Down[i]; flags[n++] = 3; }
    for (i = 0; i < Ctx->PrevCount && n < 2 * GT_MAX_CONTACTS; ++i)
        if (!Contains(Down, DownCount, Ctx->Prev[i].Id)) { all[n] = Ctx->Prev[i]; flags[n++] = 0; }
    if (!n) return;

    for (sent = 0; sent < n; sent += GT_MAX_CONTACTS) {
        GT_HID_TOUCH_REPORT rep;
        HID_XFER_PACKET pkt;
        RtlZeroMemory(&rep, sizeof(rep));
        rep.ReportId = GT_REPORTID_TOUCH;
        for (i = 0; i < GT_MAX_CONTACTS && sent + i < n; ++i) {
            rep.Finger[i].Flags = flags[sent + i];
            rep.Finger[i].ContactId = all[sent + i].Id;
            rep.Finger[i].X = all[sent + i].X;
            rep.Finger[i].Y = all[sent + i].Y;
        }
        rep.ScanTime = scan;
        rep.ContactCount = (UCHAR)(sent ? 0 : n);
        pkt.reportBuffer = (PUCHAR)&rep;
        pkt.reportBufferLen = sizeof(rep);
        pkt.reportId = GT_REPORTID_TOUCH;
        if (Ctx->Vhf) (void)VhfReadReportSubmit(Ctx->Vhf, &pkt);
    }
    Ctx->Reports++;
}
