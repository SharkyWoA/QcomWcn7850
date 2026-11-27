/*
 * WinQcomWcn7850.c - Qualcomm WCN7850 PCIe Wi-Fi 6E & Bluetooth 5.3
 * Driver for SM8550 / Xiaomi Pad 6S Pro (pci17cb,1107 + qcom,wcn7850-bt).
 */
#include "win_nt_min.h"
#include "sm8550_mmio.h"

#define WCN7850_VENDOR_ID       0x17CBU
#define WCN7850_DEVICE_ID       0x1107U
#define PCIE_CFG_VID_DID        0x0000U

typedef struct _WCN7850_STATE {
    volatile void *ecam_va;
    volatile void *parf_va;
    ULONG          pci_id;
    BOOLEAN        link_up;
} WCN7850_STATE;

static WCN7850_STATE g_Wcn;

static NTSTATUS WcnDispatch(PDEVICE_OBJECT Dev, PIRP Irp) {
    (void)Dev;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG_PTR info = 0;
    if (sl->MajorFunction == IRP_MJ_DEVICE_CONTROL &&
        sl->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(ULONG) &&
        Irp->AssociatedIrp.SystemBuffer) {
        *(ULONG *)Irp->AssociatedIrp.SystemBuffer = g_Wcn.pci_id;
        info = sizeof(ULONG);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static VOID WcnUnload(PDRIVER_OBJECT DriverObject) {
    (void)DriverObject;
    if (g_Wcn.ecam_va) MmUnmapIoSpace((PVOID)g_Wcn.ecam_va, 0x10000U);
    if (g_Wcn.parf_va) MmUnmapIoSpace((PVOID)g_Wcn.parf_va, 0x10000U);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    DriverObject->DriverUnload = WcnUnload;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) DriverObject->MajorFunction[i] = WcnDispatch;

    PHYSICAL_ADDRESS ecam_pa; ecam_pa.QuadPart = (LONGLONG)SM8550_PA_PCIE0_ECAM;
    PHYSICAL_ADDRESS parf_pa; parf_pa.QuadPart = (LONGLONG)SM8550_PA_PCIE0_PARF;
    g_Wcn.ecam_va = MmMapIoSpace(ecam_pa, 0x10000U, MmNonCached);
    g_Wcn.parf_va = MmMapIoSpace(parf_pa, 0x10000U, MmNonCached);
    if (g_Wcn.ecam_va) {
        g_Wcn.pci_id = mmio_read32(g_Wcn.ecam_va, PCIE_CFG_VID_DID);
        g_Wcn.link_up = ((g_Wcn.pci_id & 0xFFFFU) == WCN7850_VENDOR_ID);
    }
    return STATUS_SUCCESS;
}
