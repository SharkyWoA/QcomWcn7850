/*
 * WinShengWifiIts.c - SM8550 WCN7850 Zero-Polling Upper+LowerFilter MBI-SPI Bridge
 * for Xiaomi Pad 6S Pro (sheng, PCI\VEN_17CB&DEV_1107 + ACPI\SHNG0009).
 *
 * Strictly ZERO polling, 100% hardware GICv3 MBI SPIs (800..815):
 *   1. ROLE_ACPI_WIRQ (FDO on ACPI\SHNG0009):
 *      - Saves HAL-translated GIC MBI SPI 800 (unconnected, reserved for qcwlan).
 *      - Connects hardware ISRs on GIC MBI SPIs 801..815 that atomically relay to
 *        SPI 800 via GICA_SETSPI_NSR (0x17110040), ensuring every MHI/CE/DP vector
 *        (800..815) immediately wakes qcwlan's hardware WDFINTERRUPT ISRs.
 *   2. ROLE_PCI_LOWER (LowerFilter on PCI\VEN_17CB&DEV_1107, lower == pdo):
 *      - Strips unallocatable MSI requirements so BAR0 (0x60400000) has zero Code 12.
 *      - Programs WCN7850 ECAM MSI Cap 0x05 -> MsgAddr=0x17110040, MsgData=800, MME=4.
 *   3. ROLE_PCI_UPPER (UpperFilter on PCI\VEN_17CB&DEV_1107, lower != pdo):
 *      - Injects HAL-translated SPI 800 descriptor with raw offset+6 MessageCount=16
 *        so qcwlan PciDrvEvtDevicePrepareHardware creates all 16 WDFINTERRUPTs cleanly.
 */
#include "win_hid_irq.h"
#include "winsheng_klog.h"

DLLIMPORT NTSTATUS NTAPI IoGetDeviceProperty(
    PDEVICE_OBJECT DeviceObject, ULONG DeviceProperty, ULONG BufferLength,
    PVOID PropertyBuffer, PULONG ResultLength);
DLLIMPORT VOID NTAPI ExFreePool(PVOID P);

#define PA_PCIE0_EP_ECAM        0x60100000ULL
#define PA_GIC_MBI_PAGE         0x17110000ULL
#define PA_GIC_MBI_SETSPI_NSR   0x17110040U
#define WCN_MBI_SPI_BASE        800U
#define WCN_MBI_SPI_COUNT       16U
#define ITS_POOL_TAG            0x53544957U /* 'WITS' */
#define MAX_MBI_IRQS            16U

#ifndef IRP_MN_QUERY_INTERFACE
#define IRP_MN_QUERY_INTERFACE              0x08U
#endif
#ifndef IRP_MN_FILTER_RESOURCE_REQUIREMENTS
#define IRP_MN_FILTER_RESOURCE_REQUIREMENTS 0x0DU
#endif
#define DevicePropertyLegacyBusType  0x0DU
#define DevicePropertyBusNumber      0x0EU
#define DevicePropertyEnumeratorName 0x0FU

#define ROLE_ACPI_WIRQ  0U
#define ROLE_PCI_LOWER  1U
#define ROLE_PCI_UPPER  2U

static WINSHENG_KLOG g_WifiLog;
static const void * volatile g_RelocAnchor = &g_WifiLog; /* Ensures non-empty .reloc table for ARM64 ASLR */
static const WCHAR   g_WifiLogPath[]   = L"\\??\\C:\\Users\\Public\\winsheng_wifi_its.log";

static void wifi_log_flush(void) {
    /* Only flush to boot volume C: inside PnP callbacks (opening non-boot D: during StartDevice deadlocks PnP!) */
    klog_flush(&g_WifiLog, g_WifiLogPath);
}

void *memset(void *dst, int v, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)v;
    return dst;
}
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

static inline uint32_t rd32(volatile uint8_t *b, uint32_t off) { return *(volatile uint32_t *)(b + off); }
static inline uint16_t rd16(volatile uint8_t *b, uint32_t off) { return *(volatile uint16_t *)(b + off); }
static inline uint8_t  rd8(volatile uint8_t *b, uint32_t off)  { return *(volatile uint8_t *)(b + off); }
static inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
    *(volatile uint32_t *)(b + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
static inline void wr16(volatile uint8_t *b, uint32_t off, uint16_t v) {
    *(volatile uint16_t *)(b + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void wifi_sleep_ms(uint32_t ms) {
    LARGE_INTEGER iv;
    iv.QuadPart = -10000LL * (LONGLONG)ms;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &iv);
}

static uint32_t wcn_chip_rd(volatile uint8_t *bar, uint32_t *win, uint32_t off) {
    if (off < 0x80000U) return rd32(bar, off);
    uint32_t w = (off >> 19) & 0x3FU;
    if (w != *win) {
        wr32(bar, 0x310CU, 0x40000000U | w);
        (void)rd32(bar, 0x310CU);
        *win = w;
    }
    if (off >= 0x1E0E100U && off <= 0x1E0EFFCU) return rd32(bar, (off - 0x1E0E100U) & 0x7FFFFU);
    return rd32(bar, 0x80000U + (off & 0x7FFFFU));
}

static void wcn_chip_wr(volatile uint8_t *bar, uint32_t *win, uint32_t off, uint32_t val) {
    if (off < 0x80000U) { wr32(bar, off, val); return; }
    uint32_t w = (off >> 19) & 0x3FU;
    if (w != *win) {
        wr32(bar, 0x310CU, 0x40000000U | w);
        (void)rd32(bar, 0x310CU);
        *win = w;
    }
    if (off >= 0x1E0E100U && off <= 0x1E0EFFCU) wr32(bar, (off - 0x1E0E100U) & 0x7FFFFU, val);
    else wr32(bar, 0x80000U + (off & 0x7FFFFU), val);
}

static void wcn_chip_power_up_bar0(void) {
    PHYSICAL_ADDRESS bpa; bpa.QuadPart = 0x60400000ULL;
    volatile uint8_t *bar = (volatile uint8_t *)MmMapIoSpace(bpa, 0x100000U, MmNonCached);
    if (!bar) return;
    uint32_t win = 0xFFFFFFFFU;
    uint32_t v = wcn_chip_rd(bar, &win, 0x1E081B0U);
    for (unsigned i = 0; v != 0x111U && i < 5U; i++) {
        wcn_chip_wr(bar, &win, 0x1E081B0U, 0x111U);
        v = wcn_chip_rd(bar, &win, 0x1E081B0U);
    }
    wcn_chip_wr(bar, &win, 0x1E40304U, wcn_chip_rd(bar, &win, 0x1E40304U) | 0x10U);
    wifi_sleep_ms(5U);
    wcn_chip_wr(bar, &win, 0x1E08228U, 0xFFFFFFFFU);
    wcn_chip_wr(bar, &win, 0x1F8031CU, wcn_chip_rd(bar, &win, 0x1F8031CU) & ~4U);
    wcn_chip_wr(bar, &win, 0x360U, 0U); wcn_chip_wr(bar, &win, 0x368U, 0U);
    wcn_chip_wr(bar, &win, 0x394U, 0U); wcn_chip_wr(bar, &win, 0x39CU, 0U);
    wifi_sleep_ms(10U);
    wcn_chip_wr(bar, &win, 0x1F80504U, 0U);
    wifi_sleep_ms(10U);
    (void)wcn_chip_rd(bar, &win, 0x1F8060CU);
    uint32_t r3 = wcn_chip_rd(bar, &win, 0x3008U);
    wcn_chip_wr(bar, &win, 0x3008U, r3 | 1U); (void)wcn_chip_rd(bar, &win, 0x3008U); wifi_sleep_ms(10U);
    wcn_chip_wr(bar, &win, 0x3008U, r3 & ~1U); (void)wcn_chip_rd(bar, &win, 0x3008U); wifi_sleep_ms(10U);
    wr32(bar, 0x310CU, 0x40000000U | (win == 0xFFFFFFFFU ? 0U : win));
    (void)rd32(bar, 0x310CU);
    wr32(bar, 0x38U, 2U); /* MHI_CTRL_RESET */
    wifi_sleep_ms(10U);
    klog_str(&g_WifiLog, "WCN_PRE_POWERUP: done bhi="); klog_hex32(&g_WifiLog, rd32(bar, 0x28U));
    klog_str(&g_WifiLog, " ee="); klog_hex32(&g_WifiLog, rd32(bar, 0x128U));
    klog_nl(&g_WifiLog);
    MmUnmapIoSpace((PVOID)bar, 0x100000U);
}

typedef union _MM_COPY_ADDR_MIN {
    PVOID         VirtualAddress;
    LARGE_INTEGER PhysicalAddress;
} MM_COPY_ADDR_MIN;
__declspec(dllimport) NTSTATUS MmCopyMemory(PVOID TargetAddress, MM_COPY_ADDR_MIN SourceAddress, SIZE_T NumberOfBytes, ULONG Flags, PSIZE_T NumberOfBytesTransferred);
__declspec(dllimport) PVOID    MmGetVirtualForPhysical(PHYSICAL_ADDRESS PhysicalAddress);
__declspec(dllimport) BOOLEAN  MmIsAddressValid(PVOID VirtualAddress);

static void wifi_clean_dcache(const void *va, size_t len) {
    uintptr_t p = (uintptr_t)va & ~(uintptr_t)63U;
    uintptr_t end = (uintptr_t)va + len;
    for (; p < end; p += 64U) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static volatile LONG g_BhiFlushTried = 0;

static void wifi_dump_bar0_mhi(const char *tag) {
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = 0x60400000ULL;
    volatile uint8_t *b = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (!b) return;
    uint32_t reglen = rd32(b, 0x000U);
    uint32_t mhiver = rd32(b, 0x008U);
    uint32_t mhist  = rd32(b, 0x048U);
    uint32_t bhioff = rd32(b, 0x028U);
    uint32_t imglo = 0, imghi = 0, imgsz = 0, txdb = 0, intvec = 0;
    uint32_t bhiee = 0xDEAD0000U, bhist = 0xDEAD0000U, bhierr = 0xDEAD0000U;
    uint32_t dbg1 = 0, dbg2 = 0, dbg3 = 0;
    if (bhioff >= 0x100U && bhioff <= 0xE00U) {
        imglo  = rd32(b, bhioff + 0x08U);
        imghi  = rd32(b, bhioff + 0x0CU);
        imgsz  = rd32(b, bhioff + 0x10U);
        txdb   = rd32(b, bhioff + 0x18U);
        intvec = rd32(b, bhioff + 0x20U);
        bhiee  = rd32(b, bhioff + 0x28U);
        bhist  = rd32(b, bhioff + 0x2CU);
        bhierr = rd32(b, bhioff + 0x30U);
        dbg1   = rd32(b, bhioff + 0x34U);
        dbg2   = rd32(b, bhioff + 0x38U);
        dbg3   = rd32(b, bhioff + 0x3CU);
    }
    MmUnmapIoSpace((PVOID)b, 0x1000U);
    klog_str(&g_WifiLog, tag);
    klog_str(&g_WifiLog, ": len="); klog_hex32(&g_WifiLog, reglen);
    klog_str(&g_WifiLog, " ver="); klog_hex32(&g_WifiLog, mhiver);
    klog_str(&g_WifiLog, " mhist="); klog_hex32(&g_WifiLog, mhist);
    klog_str(&g_WifiLog, " bhi="); klog_hex32(&g_WifiLog, bhioff);
    klog_str(&g_WifiLog, " ee="); klog_hex32(&g_WifiLog, bhiee);
    klog_str(&g_WifiLog, " bst="); klog_hex32(&g_WifiLog, bhist);
    klog_str(&g_WifiLog, " err="); klog_hex32(&g_WifiLog, bhierr);
    klog_nl(&g_WifiLog);
    klog_str(&g_WifiLog, tag);
    klog_str(&g_WifiLog, "_BHI: img="); klog_hex32(&g_WifiLog, imghi);
    klog_str(&g_WifiLog, ":"); klog_hex32(&g_WifiLog, imglo);
    klog_str(&g_WifiLog, " sz="); klog_hex32(&g_WifiLog, imgsz);
    klog_str(&g_WifiLog, " txdb="); klog_hex32(&g_WifiLog, txdb);
    klog_str(&g_WifiLog, " ivec="); klog_hex32(&g_WifiLog, intvec);
    klog_str(&g_WifiLog, " dbg="); klog_hex32(&g_WifiLog, dbg1);
    klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, dbg2);
    klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, dbg3);
    klog_nl(&g_WifiLog);

    /* Safely inspect Root Port DBI_COMMAND, DBI_BUS_NUMBERS, EP AER, and PARF_SID_BYPASS */
    uint32_t dbi_cmd = 0xDEAD0002U, dbi_bus = 0xDEAD0004U, sid_byp = 0xDEAD0003U, ep_aer = 0xDEAD0005U;
    pa.QuadPart = 0x60000000ULL;
    volatile uint8_t *dbi = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (dbi) {
        dbi_cmd = rd32(dbi, 0x04U);
        dbi_bus = rd32(dbi, 0x18U);
        MmUnmapIoSpace((PVOID)dbi, 0x1000U);
    }
    pa.QuadPart = 0x60100000ULL;
    volatile uint8_t *cfg = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (cfg) {
        ep_aer = rd32(cfg, 0x104U);
        MmUnmapIoSpace((PVOID)cfg, 0x1000U);
    }
    pa.QuadPart = 0x01C02000ULL;
    volatile uint8_t *parf = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (parf) {
        sid_byp = rd32(parf, 0xC00U);
        MmUnmapIoSpace((PVOID)parf, 0x1000U);
    }
    klog_str(&g_WifiLog, tag);
    klog_str(&g_WifiLog, "_DMA: rp_cmd="); klog_hex32(&g_WifiLog, dbi_cmd);
    klog_str(&g_WifiLog, " rp_bus="); klog_hex32(&g_WifiLog, dbi_bus);
    klog_str(&g_WifiLog, " ep_aer="); klog_hex32(&g_WifiLog, ep_aer);
    klog_str(&g_WifiLog, " sid_byp="); klog_hex32(&g_WifiLog, sid_byp);
    klog_nl(&g_WifiLog);

    /* Read PARF_NO_SNOOP_OVERRIDE (0x01C003D4) + safe MmCopyMemory(PHYSICAL) of BHI img_pa first 16 bytes! */
    uint32_t parf_ns = 0xDEAD0006U;
    pa.QuadPart = 0x01C00000ULL;
    volatile uint8_t *parf0 = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (parf0) {
        parf_ns = rd32(parf0, 0x3D4U);
        MmUnmapIoSpace((PVOID)parf0, 0x1000U);
    }
    uint32_t w[4] = { 0, 0, 0, 0 };
    NTSTATUS cst = (NTSTATUS)0xC0000001U;
    SIZE_T got = 0;
    uint64_t img_pa = ((uint64_t)imghi << 32) | (uint64_t)imglo;
    if (img_pa >= 0x80000000ULL && img_pa < 0x300000000ULL && imgsz >= 0x1000U) {
        MM_COPY_ADDR_MIN src;
        src.PhysicalAddress.QuadPart = (LONGLONG)img_pa;
        cst = MmCopyMemory(w, src, sizeof(w), 1U /* MM_COPY_MEMORY_PHYSICAL */, &got);
    }
    klog_str(&g_WifiLog, tag);
    klog_str(&g_WifiLog, "_PARF: ns="); klog_hex32(&g_WifiLog, parf_ns);
    klog_str(&g_WifiLog, " img_st="); klog_hex32(&g_WifiLog, (uint32_t)cst);
    klog_str(&g_WifiLog, " w="); klog_hex32(&g_WifiLog, w[0]);
    klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, w[1]);
    klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, w[2]);
    klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, w[3]);
    klog_nl(&g_WifiLog);

    (void)g_BhiFlushTried;
    (void)wifi_clean_dcache;
}

static volatile LONG g_MhiWatchStop = 0;

static void wifi_dump_gic_msi(const char *tag) {
    PHYSICAL_ADDRESS pa;
    uint32_t gic_en = 0xDEAD0001U, gic_pend = 0xDEAD0002U, gic_act = 0xDEAD0003U, gic_cfg = 0xDEAD0004U;
    pa.QuadPart = 0x17100000ULL; /* GICD base on SM8550 */
    volatile uint8_t *gicd = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (gicd) {
        /* SPI 800 -> word 800/32 = 25, bit 0; ICFGR word 800/16 = 50 */
        gic_en   = rd32(gicd, 0x100U + 25U * 4U);
        gic_pend = rd32(gicd, 0x200U + 25U * 4U);
        gic_act  = rd32(gicd, 0x300U + 25U * 4U);
        gic_cfg  = rd32(gicd, 0xC00U + 50U * 4U);
        MmUnmapIoSpace((PVOID)gicd, 0x1000U);
    }

    uint32_t msi_ctrl = 0xDEAD0005U, msi_addr = 0, msi_data = 0, msi_mask = 0, msi_pend = 0;
    pa.QuadPart = (LONGLONG)PA_PCIE0_EP_ECAM;
    volatile uint8_t *cfg = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (cfg) {
        uint8_t cap = rd8(cfg, 0x34U) & 0xFCU;
        uint8_t msi_off = 0U;
        for (unsigned step = 0; step < 32U && cap >= 0x40U; step++) {
            if (rd8(cfg, cap) == 0x05U) { msi_off = cap; break; }
            cap = rd8(cfg, cap + 1U) & 0xFCU;
        }
        if (msi_off >= 0x40U) {
            msi_ctrl = rd16(cfg, msi_off + 2U);
            BOOLEAN is64 = (msi_ctrl & 0x0080U) != 0U;
            msi_addr = rd32(cfg, msi_off + 4U);
            msi_data = rd16(cfg, msi_off + (is64 ? 12U : 8U));
            if (msi_ctrl & 0x0100U) {
                uint8_t moff = (uint8_t)(msi_off + (is64 ? 16U : 12U));
                msi_mask = rd32(cfg, moff);
                msi_pend = rd32(cfg, moff + 4U);
            }
        }
        MmUnmapIoSpace((PVOID)cfg, 0x1000U);
    }

    uint32_t bhie_txst = 0, bhie_rxst = 0, bhie_txdb = 0, bhie_rxdb = 0, mhi_ctrl = 0;
    pa.QuadPart = 0x60400000ULL;
    volatile uint8_t *b = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (b) {
        mhi_ctrl = rd32(b, 0x038U);
        uint32_t bhioff = rd32(b, 0x028U);
        if (bhioff >= 0x100U && bhioff <= 0xD00U) {
            /* Standard MHI BHIe starts at bhioff + 0x100 on WCN7850 (txdb=+0x38, txst=+0x44, rxdb=+0x60, rxst=+0x6C) */
            bhie_txdb = rd32(b, bhioff + 0x138U);
            bhie_txst = rd32(b, bhioff + 0x144U);
            bhie_rxdb = rd32(b, bhioff + 0x160U);
            bhie_rxst = rd32(b, bhioff + 0x16CU);
        }
        MmUnmapIoSpace((PVOID)b, 0x1000U);
    }

    klog_str(&g_WifiLog, tag);
    klog_str(&g_WifiLog, "_GIC: en="); klog_hex32(&g_WifiLog, gic_en);
    klog_str(&g_WifiLog, " pend="); klog_hex32(&g_WifiLog, gic_pend);
    klog_str(&g_WifiLog, " act="); klog_hex32(&g_WifiLog, gic_act);
    klog_str(&g_WifiLog, " cfg="); klog_hex32(&g_WifiLog, gic_cfg);
    klog_nl(&g_WifiLog);
    klog_str(&g_WifiLog, tag);
    klog_str(&g_WifiLog, "_MSI: ctrl="); klog_hex32(&g_WifiLog, msi_ctrl);
    klog_str(&g_WifiLog, " addr="); klog_hex32(&g_WifiLog, msi_addr);
    klog_str(&g_WifiLog, " data="); klog_hex32(&g_WifiLog, msi_data);
    klog_str(&g_WifiLog, " mask="); klog_hex32(&g_WifiLog, msi_mask);
    klog_str(&g_WifiLog, " pend="); klog_hex32(&g_WifiLog, msi_pend);
    klog_nl(&g_WifiLog);
    klog_str(&g_WifiLog, tag);
    klog_str(&g_WifiLog, "_BHIE: ctrl="); klog_hex32(&g_WifiLog, mhi_ctrl);
    klog_str(&g_WifiLog, " txdb="); klog_hex32(&g_WifiLog, bhie_txdb);
    klog_str(&g_WifiLog, " txst="); klog_hex32(&g_WifiLog, bhie_txst);
    klog_str(&g_WifiLog, " rxdb="); klog_hex32(&g_WifiLog, bhie_rxdb);
    klog_str(&g_WifiLog, " rxst="); klog_hex32(&g_WifiLog, bhie_rxst);
    klog_nl(&g_WifiLog);
}

static VOID wifi_mhi_watch_thread(PVOID Ctx) {
    (void)Ctx;
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = 0x60400000ULL;
    volatile uint8_t *b = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (!b) {
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }
    uint32_t last_ee = 0xFFFFFFFFU, last_bst = 0xFFFFFFFFU, last_txdb = 0xFFFFFFFFU;
    uint32_t last_img = 0xFFFFFFFFU, last_mhist = 0xFFFFFFFFU, last_mctrl = 0xFFFFFFFFU;
    uint32_t last_btxdb = 0xFFFFFFFFU, last_btxst = 0xFFFFFFFFU, last_err = 0xFFFFFFFFU;
    for (ULONG ms = 0U; ms <= 3000U; ms += 20U) {
        if (__atomic_load_n(&g_MhiWatchStop, __ATOMIC_ACQUIRE) != 0) break;
        uint32_t mctrl  = rd32(b, 0x038U);
        uint32_t mhist  = rd32(b, 0x048U);
        uint32_t bhioff = rd32(b, 0x028U);
        uint32_t imglo = 0, imgsz = 0, txdb = 0, ee = 0, bst = 0, err = 0;
        uint32_t btxdb = 0, btxst = 0, brxdb = 0, brxst = 0;
        if (bhioff >= 0x100U && bhioff <= 0xD00U) {
            imglo = rd32(b, bhioff + 0x08U);
            imgsz = rd32(b, bhioff + 0x10U);
            txdb  = rd32(b, bhioff + 0x18U);
            ee    = rd32(b, bhioff + 0x28U);
            bst   = rd32(b, bhioff + 0x2CU);
            err   = rd32(b, bhioff + 0x30U);
            btxdb = rd32(b, bhioff + 0x138U);
            btxst = rd32(b, bhioff + 0x144U);
            brxdb = rd32(b, bhioff + 0x160U);
            brxst = rd32(b, bhioff + 0x16CU);
        }
        BOOLEAN changed = (ee != last_ee || bst != last_bst || err != last_err ||
                           txdb != last_txdb || imglo != last_img || mhist != last_mhist ||
                           mctrl != last_mctrl || btxdb != last_btxdb || btxst != last_btxst);
        if (changed || ms == 100U || ms == 300U || ms == 1000U || ms == 3000U) {
            last_ee = ee; last_bst = bst; last_err = err; last_txdb = txdb;
            last_img = imglo; last_mhist = mhist; last_mctrl = mctrl;
            last_btxdb = btxdb; last_btxst = btxst;
            klog_str(&g_WifiLog, "W@"); klog_u32(&g_WifiLog, ms);
            klog_str(&g_WifiLog, ": ee="); klog_hex32(&g_WifiLog, ee);
            klog_str(&g_WifiLog, " bst="); klog_hex32(&g_WifiLog, bst);
            klog_str(&g_WifiLog, " err="); klog_hex32(&g_WifiLog, err);
            klog_str(&g_WifiLog, " mhist="); klog_hex32(&g_WifiLog, mhist);
            klog_str(&g_WifiLog, " ctrl="); klog_hex32(&g_WifiLog, mctrl);
            klog_str(&g_WifiLog, " img="); klog_hex32(&g_WifiLog, imglo);
            klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, imgsz);
            klog_str(&g_WifiLog, " txdb="); klog_hex32(&g_WifiLog, txdb);
            klog_str(&g_WifiLog, " btx="); klog_hex32(&g_WifiLog, btxdb);
            klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, btxst);
            klog_str(&g_WifiLog, " brx="); klog_hex32(&g_WifiLog, brxdb);
            klog_str(&g_WifiLog, "/"); klog_hex32(&g_WifiLog, brxst);
            klog_nl(&g_WifiLog);
            wifi_log_flush();
        }
        wifi_sleep_ms(20U);
    }
    MmUnmapIoSpace((PVOID)b, 0x1000U);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

typedef struct __attribute__((packed)) _CM_PARTIAL_DESC_MIN {
    uint8_t Type; uint8_t ShareDisposition; uint16_t Flags;
    union {
        struct { uint32_t Level; uint32_t Vector; uint64_t Affinity; } Interrupt;
        struct { uint64_t Start; uint32_t Length; } Memory;
        uint8_t Raw[16];
    } u;
} CM_PARTIAL_DESC_MIN;

typedef struct __attribute__((packed)) _CM_FULL_DESC_MIN {
    uint32_t InterfaceType; uint32_t BusNumber; uint16_t Version; uint16_t Revision; uint32_t Count;
    CM_PARTIAL_DESC_MIN Descs[1];
} CM_FULL_DESC_MIN;

typedef struct __attribute__((packed)) _CM_RES_LIST_MIN {
    uint32_t Count; CM_FULL_DESC_MIN List[1];
} CM_RES_LIST_MIN;

typedef struct _IO_RES_DESC_MIN {
    uint8_t  Option;
    uint8_t  Type;
    uint8_t  ShareDisposition;
    uint8_t  Spare1;
    uint16_t Flags;
    uint16_t Spare2;
    union {
        struct {
            uint32_t MinimumVector;
            uint32_t MaximumVector;
            uint16_t AffinityPolicy;
            uint16_t Group;
            uint32_t PriorityPolicy;
            uint64_t TargetedProcessors;
        } Interrupt;
        struct {
            uint32_t Length;
            uint32_t Alignment;
            uint64_t MinimumAddress;
            uint64_t MaximumAddress;
        } Generic;
        uint32_t Words[6];
    } u;
} IO_RES_DESC_MIN;

typedef struct _IO_RES_LIST_MIN {
    uint16_t Version;
    uint16_t Revision;
    uint32_t Count;
    IO_RES_DESC_MIN Descriptors[1];
} IO_RES_LIST_MIN;

typedef struct _IO_RES_REQ_LIST_MIN {
    uint32_t ListSize;
    uint32_t InterfaceType;
    uint32_t BusNumber;
    uint32_t SlotNumber;
    uint32_t Reserved[3];
    uint32_t AlternativeLists;
    IO_RES_LIST_MIN List[1];
} IO_RES_REQ_LIST_MIN;

/* Shared HAL-translated SPI 800 (MME=0 routes ALL WCN7850 MSIs in silicon to SPI 800!) */
static volatile LONG       g_WirqReady = 0;
static ULONG               g_WirqCount = 0;
static ULONG               g_WirqBaseVec = WCN_MBI_SPI_BASE;
static CM_PARTIAL_DESC_MIN g_WirqRaw0;
static CM_PARTIAL_DESC_MIN g_WirqTrans0;

typedef struct _WIRQ_EXT {
    PDEVICE_OBJECT lower;
    PDEVICE_OBJECT pdo;
    ULONG          role;
    PVOID          alloc_raw;
    PVOID          alloc_trans;
    PVOID          strip_raw;
    PVOID          strip_trans;
} WIRQ_EXT;

static void program_wcn7850_msi_to_mbi(ULONG vec_base, ULONG vec_cnt) {
    PHYSICAL_ADDRESS pa;
    pa.QuadPart = (LONGLONG)PA_PCIE0_EP_ECAM;
    volatile uint8_t *cfg = (volatile uint8_t *)MmMapIoSpace(pa, 0x1000U, MmNonCached);
    if (!cfg) {
        klog_str(&g_WifiLog, "WCN_MSI: ECAM map failed\r\n");
        wifi_log_flush();
        return;
    }
    uint32_t vid_did = rd32(cfg, 0x00U);
    uint32_t cmd_sts = rd32(cfg, 0x04U);
    uint32_t bar0    = rd32(cfg, 0x10U);
    uint8_t  cap     = rd8(cfg, 0x34U) & 0xFCU;
    uint8_t  msi_off = 0U, pcie_off = 0U;
    for (unsigned step = 0; step < 32U && cap >= 0x40U; step++) {
        uint8_t cid = rd8(cfg, cap);
        if (cid == 0x05U) msi_off = cap;
        else if (cid == 0x10U) pcie_off = cap;
        cap = rd8(cfg, cap + 1U) & 0xFCU;
    }
    if (pcie_off >= 0x40U) {
        uint16_t lnkctl = rd16(cfg, pcie_off + 0x10U);
        if (lnkctl & 3U) wr16(cfg, pcie_off + 0x10U, (uint16_t)(lnkctl & ~3U));
    }
    /* Keep UEFI Linux-mainline CRC-8 BDF->SID hash enabled (PARF_SID_BYPASS=0: BDF 01:00.0 -> SID 0x1401)! */
    klog_str(&g_WifiLog, "WCN_ECAM: id="); klog_hex32(&g_WifiLog, vid_did);
    klog_str(&g_WifiLog, " cmd="); klog_hex32(&g_WifiLog, cmd_sts);
    klog_str(&g_WifiLog, " bar0="); klog_hex32(&g_WifiLog, bar0);
    klog_str(&g_WifiLog, " msi_off="); klog_hex32(&g_WifiLog, msi_off);
    klog_nl(&g_WifiLog);

    if ((vid_did & 0xFFFFU) == 0x17CBU && msi_off >= 0x40U && vec_cnt > 0U) {
        uint16_t ctrl = rd16(cfg, msi_off + 2U);
        BOOLEAN is64 = (ctrl & 0x0080U) != 0U;
        /* Program MME=0 (1 vector) so WCN7850 PCIe silicon routes ALL MSIs to exact SPI 800! */
        uint16_t mme = 0U;
        wr16(cfg, msi_off + 2U, (uint16_t)(ctrl & ~0x0001U));
        wr32(cfg, msi_off + 4U, PA_GIC_MBI_SETSPI_NSR);
        if (is64) {
            wr32(cfg, msi_off + 8U, 0U);
            wr16(cfg, msi_off + 12U, (uint16_t)vec_base);
        } else {
            wr16(cfg, msi_off + 8U, (uint16_t)vec_base);
        }
        if (ctrl & 0x0100U) {
            /* Unmask all MSI vectors in PVM so WCN7850 delivers hardware MSIs to GIC MBI SPI 800 */
            uint8_t mask_off = (uint8_t)(msi_off + (is64 ? 16U : 12U));
            wr32(cfg, mask_off, 0U);
        }
        uint16_t new_ctrl = (uint16_t)((ctrl & ~0x0070U) | (mme << 4) | 0x0001U);
        wr16(cfg, msi_off + 2U, new_ctrl);
        wr16(cfg, 0x04U, (uint16_t)((cmd_sts & 0xFFFFU) | 0x0006U));

        klog_str(&g_WifiLog, "WCN_MSI_PROG: ctrl="); klog_hex32(&g_WifiLog, rd16(cfg, msi_off + 2U));
        klog_str(&g_WifiLog, " addr="); klog_hex32(&g_WifiLog, rd32(cfg, msi_off + 4U));
        klog_str(&g_WifiLog, " data="); klog_hex32(&g_WifiLog, rd16(cfg, msi_off + (is64 ? 12U : 8U)));
        if (ctrl & 0x0100U) {
            uint8_t mask_off = (uint8_t)(msi_off + (is64 ? 16U : 12U));
            klog_str(&g_WifiLog, " mask="); klog_hex32(&g_WifiLog, rd32(cfg, mask_off));
            klog_str(&g_WifiLog, " pend="); klog_hex32(&g_WifiLog, rd32(cfg, mask_off + 4U));
        }
        klog_nl(&g_WifiLog);
    }
    wifi_log_flush();
    MmUnmapIoSpace((PVOID)cfg, 0x1000U);
}

static CM_RES_LIST_MIN *build_expanded_single_irq_cm_list(
    const CM_RES_LIST_MIN *orig, const CM_PARTIAL_DESC_MIN *irq_desc)
{
    if (!orig || orig->Count == 0U || !irq_desc) return NULL;
    ULONG base_cnt = orig->List[0].Count;
    ULONG tot_cnt = base_cnt + 1U;
    SIZE_T sz = 4U + 16U + (SIZE_T)tot_cnt * sizeof(CM_PARTIAL_DESC_MIN);
    CM_RES_LIST_MIN *out = (CM_RES_LIST_MIN *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, ITS_POOL_TAG);
    if (!out) return NULL;
    memset(out, 0, sz);
    out->Count = 1U;
    out->List[0].InterfaceType = orig->List[0].InterfaceType;
    out->List[0].BusNumber     = orig->List[0].BusNumber;
    out->List[0].Version       = orig->List[0].Version;
    out->List[0].Revision      = orig->List[0].Revision;
    out->List[0].Count         = tot_cnt;
    for (ULONG i = 0; i < base_cnt; i++) out->List[0].Descs[i] = orig->List[0].Descs[i];
    out->List[0].Descs[base_cnt] = *irq_desc;
    out->List[0].Descs[base_cnt].ShareDisposition = 3U; /* CmResourceShareShared */
    return out;
}

static CM_RES_LIST_MIN *build_stripped_cm_list(const CM_RES_LIST_MIN *orig) {
    if (!orig || orig->Count == 0U) return NULL;
    ULONG orig_cnt = orig->List[0].Count;
    ULONG keep_cnt = 0U;
    for (ULONG i = 0; i < orig_cnt; i++) {
        if (orig->List[0].Descs[i].Type != 2U) keep_cnt++;
    }
    SIZE_T sz = 4U + 16U + (SIZE_T)(keep_cnt ? keep_cnt : 1U) * sizeof(CM_PARTIAL_DESC_MIN);
    CM_RES_LIST_MIN *out = (CM_RES_LIST_MIN *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sz, ITS_POOL_TAG);
    if (!out) return NULL;
    memset(out, 0, sz);
    out->Count = 1U;
    out->List[0].InterfaceType = orig->List[0].InterfaceType;
    out->List[0].BusNumber     = orig->List[0].BusNumber;
    out->List[0].Version       = orig->List[0].Version;
    out->List[0].Revision      = orig->List[0].Revision;
    out->List[0].Count         = keep_cnt;
    ULONG j = 0U;
    for (ULONG i = 0; i < orig_cnt; i++) {
        if (orig->List[0].Descs[i].Type != 2U) out->List[0].Descs[j++] = orig->List[0].Descs[i];
    }
    return out;
}

static NTSTATUS handle_pci_lower_filter_reqs(WIRQ_EXT *e, PIRP Irp) {
    if (!IoForwardIrpSynchronously(e->lower, Irp)) {
        Irp->IoStatus.Status = STATUS_UNSUCCESSFUL;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_UNSUCCESSFUL;
    }
    NTSTATUS st = Irp->IoStatus.Status;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    IO_RES_REQ_LIST_MIN *old_req = (IO_RES_REQ_LIST_MIN *)Irp->IoStatus.Information;
    if (!old_req) old_req = (IO_RES_REQ_LIST_MIN *)sl->Parameters.Others.Argument1;

    if (NT_SUCCESS(st) && old_req && old_req->AlternativeLists == 1U) {
        uint32_t cnt = old_req->List[0].Count;
        uint32_t non_irq_cnt = 0U, irq_cnt = 0U;
        for (uint32_t i = 0; i < cnt && i < 32U; i++) {
            if (old_req->List[0].Descriptors[i].Type == 2U) irq_cnt++;
            else non_irq_cnt++;
        }
        if (irq_cnt > 0U && non_irq_cnt > 0U) {
            uint32_t new_sz = (uint32_t)(0x28U + non_irq_cnt * sizeof(IO_RES_DESC_MIN));
            IO_RES_REQ_LIST_MIN *nr = (IO_RES_REQ_LIST_MIN *)ExAllocatePool2(POOL_FLAG_NON_PAGED, new_sz, ITS_POOL_TAG);
            if (nr) {
                memset(nr, 0, new_sz);
                memcpy(nr, old_req, 0x28U);
                nr->ListSize = new_sz;
                nr->AlternativeLists = 1U;
                nr->List[0].Count = non_irq_cnt;
                uint32_t out_i = 0U;
                for (uint32_t i = 0; i < cnt; i++) {
                    if (old_req->List[0].Descriptors[i].Type == 2U) continue;
                    nr->List[0].Descriptors[out_i++] = old_req->List[0].Descriptors[i];
                }
                if (Irp->IoStatus.Information) ExFreePool(old_req);
                Irp->IoStatus.Information = (ULONG_PTR)nr;
                sl->Parameters.Others.Argument1 = nr;
                klog_str(&g_WifiLog, "LOWER_FILTER_REQ: STRIPPED_MSI keep="); klog_u32(&g_WifiLog, non_irq_cnt); klog_nl(&g_WifiLog);
                wifi_log_flush();
            }
        }
    }
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

/* ============================================================================
 * Standard WDM BUS_INTERFACE_STANDARD -> DMA_OPERATIONS Non-Cached Wrapper:
 * Forces CacheEnabled = FALSE (MmNonCached) on WCN7850 common buffers so
 * qcwlanhmt8380.sys BHI/BHIe/MHI rings are 100% DRAM-coherent on v11d without
 * triggering SM8550 CB68 coherent-AXI stall!
 * ============================================================================ */
typedef struct _DMA_ADAPTER_MIN {
    USHORT Version;
    USHORT Size;
    PVOID  DmaOperations;
} DMA_ADAPTER_MIN;

typedef struct _BUS_IFACE_STD_MIN {
    USHORT Size;
    USHORT Version;
    PVOID  Context;
    PVOID  InterfaceReference;
    PVOID  InterfaceDereference;
    PVOID  TranslateBusAddress;
    DMA_ADAPTER_MIN *(*GetDmaAdapter)(PVOID Context, PVOID DeviceDesc, PULONG NumMapRegs);
    PVOID  SetBusData;
    PVOID  GetBusData;
} BUS_IFACE_STD_MIN;

typedef PVOID (*PFN_ALLOC_CB)(DMA_ADAPTER_MIN *, ULONG, PPHYSICAL_ADDRESS, BOOLEAN);
typedef VOID  (*PFN_FREE_CB)(DMA_ADAPTER_MIN *, ULONG, PHYSICAL_ADDRESS, PVOID, BOOLEAN);
typedef PVOID (*PFN_ALLOC_CB_EX)(DMA_ADAPTER_MIN *, PPHYSICAL_ADDRESS, ULONG, PPHYSICAL_ADDRESS, BOOLEAN, ULONG);
typedef NTSTATUS (*PFN_ALLOC_DOM_CB)(DMA_ADAPTER_MIN *, PVOID, PPHYSICAL_ADDRESS, ULONG, ULONG, ULONG *, ULONG, PPHYSICAL_ADDRESS, PVOID *);
typedef PVOID (*PFN_ALLOC_CB_BOUNDS)(DMA_ADAPTER_MIN *, PPHYSICAL_ADDRESS, PPHYSICAL_ADDRESS, ULONG, ULONG, ULONG *, ULONG, PPHYSICAL_ADDRESS);

/* DMA_OPERATIONS slot indices (exact WDK 10.0.26100 wdm.h layout: Size at +0x00, PVOIDs from +0x08) */
#define DMA_OPS_IDX_ALLOC_CB        2U   /* offset 0x10 */
#define DMA_OPS_IDX_FREE_CB         3U   /* offset 0x18 */
#define DMA_OPS_IDX_ALLOC_CB_EX     19U  /* offset 0x98 */
#define DMA_OPS_IDX_ALLOC_DOM_CB    29U  /* offset 0xE8 */
#define DMA_OPS_IDX_ALLOC_CB_BOUNDS 34U  /* offset 0x110 */
#define DMA_OPS_MAX_SLOTS           48U

static DMA_ADAPTER_MIN *(*g_OrigGetDmaAdapter)(PVOID, PVOID, PULONG) = NULL;
static PVOID              g_OrigDmaOps[DMA_OPS_MAX_SLOTS];
static PVOID              g_WrapDmaOps[DMA_OPS_MAX_SLOTS];
static volatile LONG      g_DmaOpsHooked = 0;
static volatile LONG      g_DmaAllocLogCnt = 0;

static PVOID WifiHookAllocCb(DMA_ADAPTER_MIN *Ad, ULONG Len, PPHYSICAL_ADDRESS LogAddr, BOOLEAN CacheEn) {
    PFN_ALLOC_CB fn = (PFN_ALLOC_CB)g_OrigDmaOps[DMA_OPS_IDX_ALLOC_CB];
    PVOID va = fn ? fn(Ad, Len, LogAddr, FALSE /* Force MmNonCached */) : NULL;
    LONG n = __atomic_add_fetch(&g_DmaAllocLogCnt, 1, __ATOMIC_ACQ_REL);
    if (n <= 16) {
        klog_str(&g_WifiLog, "DMA_ALLOC_CB: len="); klog_hex32(&g_WifiLog, Len);
        klog_str(&g_WifiLog, " origC="); klog_u32(&g_WifiLog, CacheEn ? 1U : 0U);
        klog_str(&g_WifiLog, " pa="); klog_hex32(&g_WifiLog, LogAddr ? (uint32_t)LogAddr->QuadPart : 0U);
        klog_str(&g_WifiLog, " ok="); klog_u32(&g_WifiLog, va ? 1U : 0U);
        klog_nl(&g_WifiLog);
        wifi_log_flush();
    }
    return va;
}

static VOID WifiHookFreeCb(DMA_ADAPTER_MIN *Ad, ULONG Len, PHYSICAL_ADDRESS LogAddr, PVOID Va, BOOLEAN CacheEn) {
    (void)CacheEn;
    PFN_FREE_CB fn = (PFN_FREE_CB)g_OrigDmaOps[DMA_OPS_IDX_FREE_CB];
    if (fn) fn(Ad, Len, LogAddr, Va, FALSE /* Match MmNonCached */);
}

static PVOID WifiHookAllocCbEx(DMA_ADAPTER_MIN *Ad, PPHYSICAL_ADDRESS MaxAddr, ULONG Len, PPHYSICAL_ADDRESS LogAddr, BOOLEAN CacheEn, ULONG Node) {
    PFN_ALLOC_CB_EX fn = (PFN_ALLOC_CB_EX)g_OrigDmaOps[DMA_OPS_IDX_ALLOC_CB_EX];
    PVOID va = fn ? fn(Ad, MaxAddr, Len, LogAddr, FALSE /* Force MmNonCached */, Node) : NULL;
    LONG n = __atomic_add_fetch(&g_DmaAllocLogCnt, 1, __ATOMIC_ACQ_REL);
    if (n <= 16) {
        klog_str(&g_WifiLog, "DMA_ALLOC_EX: len="); klog_hex32(&g_WifiLog, Len);
        klog_str(&g_WifiLog, " origC="); klog_u32(&g_WifiLog, CacheEn ? 1U : 0U);
        klog_str(&g_WifiLog, " pa="); klog_hex32(&g_WifiLog, LogAddr ? (uint32_t)LogAddr->QuadPart : 0U);
        klog_str(&g_WifiLog, " ok="); klog_u32(&g_WifiLog, va ? 1U : 0U);
        klog_nl(&g_WifiLog);
        wifi_log_flush();
    }
    return va;
}

static NTSTATUS WifiHookAllocDomCb(DMA_ADAPTER_MIN *Ad, PVOID Dom, PPHYSICAL_ADDRESS MaxAddr, ULONG Len, ULONG Flags, ULONG *CacheType, ULONG Node, PPHYSICAL_ADDRESS LogAddr, PVOID *Va) {
    ULONG nc = 0U; /* MmNonCached */
    ULONG orig = CacheType ? *CacheType : 0xFFU;
    PFN_ALLOC_DOM_CB fn = (PFN_ALLOC_DOM_CB)g_OrigDmaOps[DMA_OPS_IDX_ALLOC_DOM_CB];
    NTSTATUS st = fn ? fn(Ad, Dom, MaxAddr, Len, Flags, &nc, Node, LogAddr, Va) : STATUS_NOT_IMPLEMENTED;
    LONG n = __atomic_add_fetch(&g_DmaAllocLogCnt, 1, __ATOMIC_ACQ_REL);
    if (n <= 16) {
        klog_str(&g_WifiLog, "DMA_ALLOC_DOM: len="); klog_hex32(&g_WifiLog, Len);
        klog_str(&g_WifiLog, " origCT="); klog_u32(&g_WifiLog, orig);
        klog_str(&g_WifiLog, " st="); klog_hex32(&g_WifiLog, (uint32_t)st);
        klog_nl(&g_WifiLog);
        wifi_log_flush();
    }
    return st;
}

static PVOID WifiHookAllocCbBounds(DMA_ADAPTER_MIN *Ad, PPHYSICAL_ADDRESS MinAddr, PPHYSICAL_ADDRESS MaxAddr, ULONG Len, ULONG Flags, ULONG *CacheType, ULONG Node, PPHYSICAL_ADDRESS LogAddr) {
    ULONG nc = 0U; /* MmNonCached */
    ULONG orig = CacheType ? *CacheType : 0xFFU;
    PFN_ALLOC_CB_BOUNDS fn = (PFN_ALLOC_CB_BOUNDS)g_OrigDmaOps[DMA_OPS_IDX_ALLOC_CB_BOUNDS];
    PVOID va = fn ? fn(Ad, MinAddr, MaxAddr, Len, Flags, &nc, Node, LogAddr) : NULL;
    LONG n = __atomic_add_fetch(&g_DmaAllocLogCnt, 1, __ATOMIC_ACQ_REL);
    if (n == 1 || n == 100 || n == 250) {
        klog_str(&g_WifiLog, "DMA_ALLOC_BND: #"); klog_u32(&g_WifiLog, (ULONG)n);
        klog_str(&g_WifiLog, " len="); klog_hex32(&g_WifiLog, Len);
        klog_str(&g_WifiLog, " origCT="); klog_u32(&g_WifiLog, orig);
        klog_str(&g_WifiLog, " pa="); klog_hex32(&g_WifiLog, LogAddr ? (uint32_t)LogAddr->QuadPart : 0U);
        klog_str(&g_WifiLog, " ok="); klog_u32(&g_WifiLog, va ? 1U : 0U);
        klog_nl(&g_WifiLog);
        wifi_log_flush();
    }
    return va;
}

static DMA_ADAPTER_MIN *WifiHookGetDmaAdapter(PVOID Context, PVOID DeviceDesc, PULONG NumMapRegs) {
    DMA_ADAPTER_MIN *ad = g_OrigGetDmaAdapter ? g_OrigGetDmaAdapter(Context, DeviceDesc, NumMapRegs) : NULL;
    if (ad && ad->DmaOperations) {
        ULONG ops_sz = *(const ULONG *)ad->DmaOperations;
        if (ops_sz >= (DMA_OPS_IDX_FREE_CB + 1U) * sizeof(PVOID) && ops_sz <= sizeof(g_WrapDmaOps)) {
            if (__atomic_exchange_n(&g_DmaOpsHooked, 1, __ATOMIC_ACQ_REL) == 0) {
                memcpy(g_OrigDmaOps, ad->DmaOperations, ops_sz);
                memcpy(g_WrapDmaOps, ad->DmaOperations, ops_sz);
                if (ops_sz > DMA_OPS_IDX_ALLOC_CB * sizeof(PVOID) && g_OrigDmaOps[DMA_OPS_IDX_ALLOC_CB])
                    g_WrapDmaOps[DMA_OPS_IDX_ALLOC_CB] = (PVOID)WifiHookAllocCb;
                if (ops_sz > DMA_OPS_IDX_FREE_CB * sizeof(PVOID) && g_OrigDmaOps[DMA_OPS_IDX_FREE_CB])
                    g_WrapDmaOps[DMA_OPS_IDX_FREE_CB] = (PVOID)WifiHookFreeCb;
                if (ops_sz > DMA_OPS_IDX_ALLOC_CB_EX * sizeof(PVOID) && g_OrigDmaOps[DMA_OPS_IDX_ALLOC_CB_EX])
                    g_WrapDmaOps[DMA_OPS_IDX_ALLOC_CB_EX] = (PVOID)WifiHookAllocCbEx;
                if (ops_sz > DMA_OPS_IDX_ALLOC_DOM_CB * sizeof(PVOID) && g_OrigDmaOps[DMA_OPS_IDX_ALLOC_DOM_CB])
                    g_WrapDmaOps[DMA_OPS_IDX_ALLOC_DOM_CB] = (PVOID)WifiHookAllocDomCb;
                if (ops_sz > DMA_OPS_IDX_ALLOC_CB_BOUNDS * sizeof(PVOID) && g_OrigDmaOps[DMA_OPS_IDX_ALLOC_CB_BOUNDS])
                    g_WrapDmaOps[DMA_OPS_IDX_ALLOC_CB_BOUNDS] = (PVOID)WifiHookAllocCbBounds;
            }
            ad->DmaOperations = (PVOID)g_WrapDmaOps;
            klog_str(&g_WifiLog, "DMA_HOOK: noncached ops installed sz="); klog_u32(&g_WifiLog, ops_sz);
            klog_str(&g_WifiLog, " ver="); klog_u32(&g_WifiLog, ad->Version);
            klog_nl(&g_WifiLog);
            wifi_log_flush();
        }
    }
    return ad;
}

static BOOLEAN is_guid_bus_iface_std(const uint8_t *g) {
    /* GUID_BUS_INTERFACE_STANDARD = {496B8280-6F25-11D0-BEAF-08002BE2092F} */
    static const uint8_t expect[16] = {
        0x80, 0x82, 0x6B, 0x49, 0x25, 0x6F, 0xD0, 0x11,
        0xBE, 0xAF, 0x08, 0x00, 0x2B, 0xE2, 0x09, 0x2F
    };
    if (!g) return FALSE;
    for (unsigned i = 0; i < 16U; i++) {
        if (g[i] != expect[i]) return FALSE;
    }
    return TRUE;
}

static NTSTATUS handle_pci_lower_query_iface(WIRQ_EXT *e, PIRP Irp) {
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    const uint8_t *guid = (const uint8_t *)sl->Parameters.Others.Argument1;
    USHORT sz = (USHORT)((uintptr_t)sl->Parameters.Others.Argument2 & 0xFFFFU);
    BUS_IFACE_STD_MIN *iface = (BUS_IFACE_STD_MIN *)sl->Parameters.Others.Argument3;
    BOOLEAN match = is_guid_bus_iface_std(guid);
    if (!IoForwardIrpSynchronously(e->lower, Irp)) {
        Irp->IoStatus.Status = STATUS_UNSUCCESSFUL;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_UNSUCCESSFUL;
    }
    NTSTATUS st = Irp->IoStatus.Status;
    if (match && NT_SUCCESS(st) && iface && sz >= sizeof(BUS_IFACE_STD_MIN) && iface->GetDmaAdapter) {
        g_OrigGetDmaAdapter = iface->GetDmaAdapter;
        iface->GetDmaAdapter = WifiHookGetDmaAdapter;
        klog_str(&g_WifiLog, "LOWER_QI: hooked BUS_INTERFACE_STANDARD GetDmaAdapter\r\n");
        wifi_log_flush();
    }
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS WirqPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    WIRQ_EXT *e = (WIRQ_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sl->MinorFunction;

    if (e->role == ROLE_PCI_UPPER) {
        if (minor == IRP_MN_START_DEVICE) {
            const CM_RES_LIST_MIN *raw   = (const CM_RES_LIST_MIN *)sl->Parameters.Others.Argument1;
            const CM_RES_LIST_MIN *trans = (const CM_RES_LIST_MIN *)sl->Parameters.Others.Argument2;
            klog_str(&g_WifiLog, "UPPER_START: wirq_ready="); klog_u32(&g_WifiLog, (ULONG)g_WirqReady);
            klog_str(&g_WifiLog, " wirq_cnt="); klog_u32(&g_WifiLog, g_WirqCount); klog_nl(&g_WifiLog);

            if (!g_WirqReady || g_WirqCount == 0U) {
                klog_str(&g_WifiLog, "UPPER_START: deferring until WIRQ ready\r\n");
                wifi_log_flush();
                Irp->IoStatus.Status = STATUS_DEVICE_NOT_READY;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_DEVICE_NOT_READY;
            }

            /* Prepare single CM_PARTIAL_RESOURCE_DESCRIPTOR with raw offset+6 MessageCount=16
             * and translated HAL GIC MBI SPI 800 (Flags=0x0001 Latched, Shared) so qcwlan's
             * PciDrvEvtDevicePrepareHardware creates all 16 WDFINTERRUPTs cleanly! */
            CM_PARTIAL_DESC_MIN inj_raw   = g_WirqRaw0;
            CM_PARTIAL_DESC_MIN inj_trans = g_WirqTrans0;
            inj_raw.Flags = 0x0001U;   /* CM_RESOURCE_INTERRUPT_LATCHED (line-based WDF connect) */
            inj_trans.Flags = 0x0001U;
            inj_raw.u.Interrupt.Level = ((WCN_MBI_SPI_COUNT & 0xFFFFU) << 16) | (g_WirqBaseVec & 0xFFFFU);

            if (e->alloc_raw)   { ExFreePool(e->alloc_raw);   e->alloc_raw = NULL; }
            if (e->alloc_trans) { ExFreePool(e->alloc_trans); e->alloc_trans = NULL; }
            CM_RES_LIST_MIN *exp_raw   = build_expanded_single_irq_cm_list(raw,   &inj_raw);
            CM_RES_LIST_MIN *exp_trans = build_expanded_single_irq_cm_list(trans, &inj_trans);
            e->alloc_raw   = exp_raw;
            e->alloc_trans = exp_trans;

            klog_str(&g_WifiLog, "UPPER_INJECT_1IRQ: raw_lvl="); klog_hex32(&g_WifiLog, inj_raw.u.Interrupt.Level);
            klog_str(&g_WifiLog, " trans_vec="); klog_hex32(&g_WifiLog, inj_trans.u.Interrupt.Vector);
            klog_str(&g_WifiLog, " trans_lvl="); klog_hex32(&g_WifiLog, inj_trans.u.Interrupt.Level);
            klog_nl(&g_WifiLog);
            wifi_dump_bar0_mhi("MHI_PRE");
            wifi_log_flush();

            static volatile LONG g_StartTries = 0;
            LONG try_no = __atomic_add_fetch(&g_StartTries, 1, __ATOMIC_ACQ_REL);
            if (try_no > 1) {
                klog_str(&g_WifiLog, "UPPER_START_FASTFAIL: try="); klog_u32(&g_WifiLog, (ULONG)try_no); klog_nl(&g_WifiLog);
                wifi_log_flush();
                Irp->IoStatus.Status = STATUS_UNSUCCESSFUL;
                IoCompleteRequest(Irp, IO_NO_INCREMENT);
                return STATUS_UNSUCCESSFUL;
            }

            NTSTATUS st = STATUS_UNSUCCESSFUL;
            PVOID saved_a1 = sl->Parameters.Others.Argument1;
            PVOID saved_a2 = sl->Parameters.Others.Argument2;
            if (exp_raw)   sl->Parameters.Others.Argument1 = exp_raw;
            if (exp_trans) sl->Parameters.Others.Argument2 = exp_trans;

            __atomic_store_n(&g_MhiWatchStop, 0, __ATOMIC_RELEASE);
            HANDLE hWatch = NULL;
            if (NT_SUCCESS(PsCreateSystemThread(&hWatch, 0x001F03FFU, NULL, NULL, NULL, wifi_mhi_watch_thread, NULL)) && hWatch) {
                ZwClose(hWatch);
            }

            if (IoForwardIrpSynchronously(e->lower, Irp)) {
                st = Irp->IoStatus.Status;
            }
            __atomic_store_n(&g_MhiWatchStop, 1, __ATOMIC_RELEASE);
            sl->Parameters.Others.Argument1 = saved_a1;
            sl->Parameters.Others.Argument2 = saved_a2;

            klog_str(&g_WifiLog, "UPPER_START_DONE: qcwlan_st="); klog_hex32(&g_WifiLog, (uint32_t)st);
            klog_nl(&g_WifiLog);
            wifi_dump_bar0_mhi("MHI_POST");
            wifi_dump_gic_msi("MHI_POST");
            wifi_log_flush();
            Irp->IoStatus.Status = st;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return st;
        }
        if (minor == IRP_MN_REMOVE_DEVICE) {
            IoSkipCurrentIrpStackLocation(Irp);
            NTSTATUS st = IoCallDriver(e->lower, Irp);
            if (e->alloc_raw)   { ExFreePool(e->alloc_raw);   e->alloc_raw = NULL; }
            if (e->alloc_trans) { ExFreePool(e->alloc_trans); e->alloc_trans = NULL; }
            IoDetachDevice(e->lower);
            IoDeleteDevice(Dev);
            return st;
        }
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(e->lower, Irp);
    }

    if (e->role == ROLE_PCI_LOWER) {
        if (minor == IRP_MN_QUERY_INTERFACE) {
            return handle_pci_lower_query_iface(e, Irp);
        }
        if (minor == IRP_MN_FILTER_RESOURCE_REQUIREMENTS) {
            return handle_pci_lower_filter_reqs(e, Irp);
        }
        if (minor == IRP_MN_START_DEVICE) {
            const CM_RES_LIST_MIN *raw   = (const CM_RES_LIST_MIN *)sl->Parameters.Others.Argument1;
            const CM_RES_LIST_MIN *trans = (const CM_RES_LIST_MIN *)sl->Parameters.Others.Argument2;
            if (e->strip_raw)   { ExFreePool(e->strip_raw);   e->strip_raw = NULL; }
            if (e->strip_trans) { ExFreePool(e->strip_trans); e->strip_trans = NULL; }
            CM_RES_LIST_MIN *sraw   = build_stripped_cm_list(raw);
            CM_RES_LIST_MIN *strans = build_stripped_cm_list(trans);
            e->strip_raw   = sraw;
            e->strip_trans = strans;

            PVOID saved_a1 = sl->Parameters.Others.Argument1;
            PVOID saved_a2 = sl->Parameters.Others.Argument2;
            if (sraw)   sl->Parameters.Others.Argument1 = sraw;
            if (strans) sl->Parameters.Others.Argument2 = strans;
            NTSTATUS st = STATUS_UNSUCCESSFUL;
            if (IoForwardIrpSynchronously(e->lower, Irp)) {
                st = Irp->IoStatus.Status;
            }
            sl->Parameters.Others.Argument1 = saved_a1;
            sl->Parameters.Others.Argument2 = saved_a2;

            klog_str(&g_WifiLog, "LOWER_START_PCI_ST="); klog_hex32(&g_WifiLog, (uint32_t)st); klog_nl(&g_WifiLog);
            if (NT_SUCCESS(st)) {
                program_wcn7850_msi_to_mbi(g_WirqBaseVec, g_WirqCount ? g_WirqCount : WCN_MBI_SPI_COUNT);
                wcn_chip_power_up_bar0();
                wifi_log_flush();
            } else {
                wifi_log_flush();
            }
            Irp->IoStatus.Status = st;
            IoCompleteRequest(Irp, IO_NO_INCREMENT);
            return st;
        }
        if (minor == IRP_MN_REMOVE_DEVICE) {
            IoSkipCurrentIrpStackLocation(Irp);
            NTSTATUS st = IoCallDriver(e->lower, Irp);
            if (e->strip_raw)   { ExFreePool(e->strip_raw);   e->strip_raw = NULL; }
            if (e->strip_trans) { ExFreePool(e->strip_trans); e->strip_trans = NULL; }
            IoDetachDevice(e->lower);
            IoDeleteDevice(Dev);
            return st;
        }
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(e->lower, Irp);
    }

    /* ROLE_ACPI_WIRQ: Save HAL-translated GIC MBI SPI 800 for qcwlan (no relay needed with MME=0) */
    if (minor == IRP_MN_START_DEVICE) {
        const CM_RES_LIST_MIN *raw   = (const CM_RES_LIST_MIN *)sl->Parameters.Others.Argument1;
        const CM_RES_LIST_MIN *trans = (const CM_RES_LIST_MIN *)sl->Parameters.Others.Argument2;
        NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;
        if (IoForwardIrpSynchronously(e->lower, Irp)) {
            st = Irp->IoStatus.Status;
            if (NT_SUCCESS(st) && raw && trans && raw->Count >= 1U && trans->Count >= 1U) {
                ULONG cnt = raw->List[0].Count;
                if (trans->List[0].Count < cnt) cnt = trans->List[0].Count;
                ULONG found = 0U;
                for (ULONG i = 0; i < cnt && found < MAX_MBI_IRQS; i++) {
                    if (raw->List[0].Descs[i].Type != 2U) continue;
                    if (found == 0U) {
                        g_WirqRaw0    = raw->List[0].Descs[i];
                        g_WirqTrans0  = trans->List[0].Descs[i];
                        g_WirqBaseVec = raw->List[0].Descs[i].u.Interrupt.Vector;
                    }
                    found++;
                }
                g_WirqCount = found;
                __atomic_store_n(&g_WirqReady, (found > 0U) ? 1 : 0, __ATOMIC_RELEASE);
                klog_str(&g_WifiLog, "WIRQ_READY: base="); klog_u32(&g_WifiLog, g_WirqBaseVec);
                klog_str(&g_WifiLog, " total="); klog_u32(&g_WifiLog, found);
                klog_str(&g_WifiLog, " tvec="); klog_hex32(&g_WifiLog, g_WirqTrans0.u.Interrupt.Vector);
                klog_str(&g_WifiLog, " tlvl="); klog_hex32(&g_WifiLog, g_WirqTrans0.u.Interrupt.Level);
                klog_nl(&g_WifiLog);
                wifi_log_flush();
            }
        }
        Irp->IoStatus.Status = st;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    if (minor == IRP_MN_REMOVE_DEVICE) {
        IoSkipCurrentIrpStackLocation(Irp);
        NTSTATUS st = IoCallDriver(e->lower, Irp);
        IoDetachDevice(e->lower);
        IoDeleteDevice(Dev);
        return st;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(e->lower, Irp);
}

static NTSTATUS WirqPower(PDEVICE_OBJECT Dev, PIRP Irp) {
    WIRQ_EXT *e = (WIRQ_EXT *)Dev->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(e->lower, Irp);
}

static NTSTATUS WirqPass(PDEVICE_OBJECT Dev, PIRP Irp) {
    WIRQ_EXT *e = (WIRQ_EXT *)Dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(e->lower, Irp);
}

static NTSTATUS WirqAddDevice(PDRIVER_OBJECT Drv, PDEVICE_OBJECT Pdo) {
    PDEVICE_OBJECT fdo = NULL;
    NTSTATUS st = IoCreateDevice(Drv, sizeof(WIRQ_EXT), NULL, FILE_DEVICE_UNKNOWN, 0, FALSE, &fdo);
    if (!NT_SUCCESS(st)) return st;
    WIRQ_EXT *e = (WIRQ_EXT *)fdo->DeviceExtension;
    memset(e, 0, sizeof(*e));
    e->pdo = Pdo;

    WCHAR enum_name[32];
    ULONG legacy_bus = 0xFFFFFFFFU;
    ULONG ret_len = 0;
    BOOLEAN is_pci = FALSE;
    memset(enum_name, 0, sizeof(enum_name));
    NTSTATUS st_bus = IoGetDeviceProperty(Pdo, DevicePropertyLegacyBusType, sizeof(legacy_bus), &legacy_bus, &ret_len);
    NTSTATUS st_enm = IoGetDeviceProperty(Pdo, DevicePropertyEnumeratorName, sizeof(enum_name) - 2U, enum_name, &ret_len);
    if ((NT_SUCCESS(st_bus) && legacy_bus == 5U) ||
        (NT_SUCCESS(st_enm) && enum_name[0] == L'P' && enum_name[1] == L'C' && enum_name[2] == L'I' && enum_name[3] == 0)) {
        is_pci = TRUE;
    }

    e->lower = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!e->lower) { IoDeleteDevice(fdo); return STATUS_NO_SUCH_DEVICE; }
    if (!is_pci) {
        e->role = ROLE_ACPI_WIRQ;
    } else if (e->lower == Pdo) {
        e->role = ROLE_PCI_LOWER;
    } else {
        e->role = ROLE_PCI_UPPER;
    }

    fdo->Flags |= DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;

    klog_str(&g_WifiLog, "ADD_DEVICE: role="); klog_u32(&g_WifiLog, e->role);
    klog_str(&g_WifiLog, " bus="); klog_u32(&g_WifiLog, legacy_bus);
    klog_nl(&g_WifiLog);
    wifi_log_flush();
    return STATUS_SUCCESS;
}

static VOID WirqUnload(PDRIVER_OBJECT Drv) { (void)Drv; }

NTSTATUS DriverEntry(PDRIVER_OBJECT Drv, PUNICODE_STRING RegPath) {
    (void)RegPath;
    Drv->DriverUnload = WirqUnload;
    Drv->DriverExtension->AddDevice = WirqAddDevice;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) Drv->MajorFunction[i] = WirqPass;
    Drv->MajorFunction[IRP_MJ_PNP]   = WirqPnp;
    Drv->MajorFunction[IRP_MJ_POWER] = WirqPower;

    (void)g_RelocAnchor;
    klog_reset(&g_WifiLog);
    klog_str(&g_WifiLog, "=== WinShengWifiIts v1.18.0.0 (Non-Cached DMA CommonBuffer Wrapper + Unmasked MBI SPI 800) ===\r\n");
    wifi_log_flush();
    return STATUS_SUCCESS;
}
