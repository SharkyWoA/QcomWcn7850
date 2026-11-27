/*
 * WinQcomWcn7850.c - Qualcomm WCN7850 PCIe Wi-Fi 6E & Bluetooth 5.3
 * Driver for SM8550 / Xiaomi Pad 6S Pro (pci17cb,1107 + qcom,wcn7850-bt).
 * Clock-gated PnP driver: NEVER touches PCIe0 ECAM (0x60000000) unless GCC PCIe0
 * CFG/MSTR/SLV clocks are verified active (prevents WHEA 0x124 SError).
 */
#include "win_hid_irq.h"
#include "sm8550_mmio.h"
#include "sm8550_geni.h"

#define WCN7850_VENDOR_ID       0x17CBU
#define WCN7850_DEVICE_ID       0x1107U
#define PCIE_CFG_VID_DID        0x0000U

typedef struct _WCN7850_EXT {
    PDEVICE_OBJECT lower_dev;
    volatile void *gcc_va;
    volatile void *ecam_va;
    volatile void *parf_va;
    ULONG          pci_id;
    BOOLEAN        link_up;
} WCN7850_EXT;

static NTSTATUS WcnPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    WCN7850_EXT *ext = (WCN7850_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sl->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        PHYSICAL_ADDRESS gcc_pa; gcc_pa.QuadPart = (LONGLONG)SM8550_PA_GCC;
        ext->gcc_va = MmMapIoSpace(gcc_pa, 0x70000U, MmNonCached);
        if (ext->gcc_va &&
            geni_gcc_clock_ready(ext->gcc_va, SM8550_GCC_PCIE0_CFG_AHB_CBCR) &&
            geni_gcc_clock_ready(ext->gcc_va, SM8550_GCC_PCIE0_MSTR_AXI_CBCR) &&
            geni_gcc_clock_ready(ext->gcc_va, SM8550_GCC_PCIE0_SLV_AXI_CBCR)) {
            PHYSICAL_ADDRESS ecam_pa; ecam_pa.QuadPart = (LONGLONG)SM8550_PA_PCIE0_ECAM;
            PHYSICAL_ADDRESS parf_pa; parf_pa.QuadPart = (LONGLONG)SM8550_PA_PCIE0_PARF;
            ext->ecam_va = MmMapIoSpace(ecam_pa, 0x10000U, MmNonCached);
            ext->parf_va = MmMapIoSpace(parf_pa, 0x10000U, MmNonCached);
            if (ext->ecam_va) {
                ext->pci_id = mmio_read32(ext->ecam_va, PCIE_CFG_VID_DID);
                ext->link_up = ((ext->pci_id & 0xFFFFU) == WCN7850_VENDOR_ID);
            }
        }
    } else if (minor == IRP_MN_REMOVE_DEVICE) {
        if (ext->ecam_va) { MmUnmapIoSpace((PVOID)ext->ecam_va, 0x10000U); ext->ecam_va = NULL; }
        if (ext->parf_va) { MmUnmapIoSpace((PVOID)ext->parf_va, 0x10000U); ext->parf_va = NULL; }
        if (ext->gcc_va)  { MmUnmapIoSpace((PVOID)ext->gcc_va, 0x70000U); ext->gcc_va = NULL; }
        PDEVICE_OBJECT lower = ext->lower_dev;
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IoCallDriver(lower, Irp);
        IoDetachDevice(lower);
        IoDeleteDevice(Dev);
        return st;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->lower_dev, Irp);
}

static NTSTATUS WcnDispatch(PDEVICE_OBJECT Dev, PIRP Irp) {
    WCN7850_EXT *ext = (WCN7850_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    ULONG_PTR info = 0;
    if (sl->MajorFunction == IRP_MJ_DEVICE_CONTROL &&
        sl->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(ULONG) &&
        Irp->AssociatedIrp.SystemBuffer) {
        *(ULONG *)Irp->AssociatedIrp.SystemBuffer = ext->pci_id;
        info = sizeof(ULONG);
    }
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS WcnAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo) {
    PDEVICE_OBJECT fdo = NULL;
    NTSTATUS st = IoCreateDevice(DriverObject, sizeof(WCN7850_EXT), NULL, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    WCN7850_EXT *ext = (WCN7850_EXT *)fdo->DeviceExtension;
    for (size_t i = 0; i < sizeof(*ext); i++) ((uint8_t *)ext)[i] = 0;
    ext->lower_dev = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!ext->lower_dev) { IoDeleteDevice(fdo); return STATUS_UNSUCCESSFUL; }
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID WcnUnload(PDRIVER_OBJECT DriverObject) { (void)DriverObject; }

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    DriverObject->DriverUnload = WcnUnload;
    DriverObject->DriverExtension->AddDevice = WcnAddDevice;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) DriverObject->MajorFunction[i] = WcnDispatch;
    DriverObject->MajorFunction[IRP_MJ_PNP] = WcnPnp;
    return STATUS_SUCCESS;
}
