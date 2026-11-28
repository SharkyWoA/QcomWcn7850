/*
 * WinQcomWcn7850.c - Mainline-Linux Qualcomm SM8550 PCIe0 RC + WCN7850 Wi-Fi 6E
 * MHI / BHI / BHIe Firmware Loader Driver for Xiaomi Pad 6S Pro (sheng, ARM64).
 *
 * Strictly follows mainline Linux (pcie-qcom.c, phy-qcom-qmp-pcie.c, ath12k/pci.c)
 * and verified board code (UniXNU-sheng WifiProbe.cpp + WifiPcieTables.h + MhiBoot.c):
 *   1. PMK8550 GPIO3 32kHz sleep clock (SPMI v7 PPID 0x0BA)
 *   2. WCN7850 6-rail PMU via RPMh CMD_DB + APPS RSC DRV2 + SN7 PCIe NoC BCM vote
 *   3. TLMM WLAN_EN (GPIO 80), PERST# (GPIO 94), CLKREQ# (GPIO 95)
 *   4. GCC PCIe0 + PHY GDSCs, Aux/Rchng/Pipe clocks, TCSR_CLKREF, BCR resets
 *   5. PARF 2.7.0 + QMP v5 Gen3 x2 PHY tables + CRC-8 SID hash (0x0100 -> 0x1401)
 *   6. Root Port DBI + PERST# release + LTSSM L0 link training -> VID:DID 17CB:1107
 *   7. Outbound iATU CFG/MEM windows + BAR0 mapping + ath12k chipPowerUp
 *   8. MHI BHI/BHIe firmware download (amss.bin -> Mission Mode MhiEeAmss)
 *   9. Proper IRP_MJ_POWER (PoStartNextPowerIrp + PoCallDriver) for Modern Standby S0ix
 *  10. Write-through telemetry to C:\Users\Public\winsheng_wifi.log
 */
#include "win_hid_irq.h"
#include "sm8550_mmio.h"
#include "sm8550_tlmm.h"
#include "winsheng_klog.h"
#include "WifiPcieTables.h"
#include "QcomRpmh.h"
#include "MhiBoot.h"

#define WCN7850_VENDOR_ID       0x17CBU
#define WCN7850_DEVICE_ID       0x1107U

#define PA_PCIE0_PARF           0x01C00000ULL
#define PA_PCIE0_PHY            0x01C06000ULL
#define PA_TCSR_CLKREF          0x01FD5000ULL
#define PA_PCIE0_DBI            0x60000000ULL
#define PA_PCIE0_ATU            0x60001000ULL
#define PA_PCIE0_CFG            0x60100000ULL
#define PA_PCIE0_MEM            0x60300000ULL
#define SZ_PCIE0_MEM            0x03D00000ULL

/* GCC PCIe0 offsets (gcc-sm8550.c) */
#define GCC_VOTE_0              0x52000U
#define GCC_VOTE_8              0x52008U
#define GCC_COLLAPSE            0x52020U
#define GCC_PCIE0_BCR           0x6B000U
#define GCC_PCIE0_GDSC          0x6B004U
#define GCC_PCIE0_RCHNG_RCG     0x6B058U
#define GCC_PCIE0_PIPE_MUX      0x6B070U
#define GCC_PCIE0_AUX_RCG       0x6B074U
#define GCC_PCIE0_PHY_GDSC      0x6C000U
#define GCC_PCIE0_PHY_BCR       0x6C01CU
#define GCC_VOTE8_BITS          0x7FU
#define GCC_VOTE0_BITS          ((1U << 12) | (1U << 19) | (1U << 22))

/* PARF offsets */
#define PARF_SYS_CTRL           0x0000U
#define PARF_PM_CTRL            0x0020U
#define PARF_PHY_CTRL           0x0040U
#define PARF_MHI_CLK_RST        0x0174U
#define PARF_AXI_HALT           0x01A8U
#define PARF_LTSSM              0x01B0U
#define PARF_DBI_BASE           0x0350U
#define PARF_DBI_BASE_HI        0x0354U
#define PARF_SLV_SPACE          0x0358U
#define PARF_SLV_SPACE_HI       0x035CU
#define PARF_ATU_BASE           0x0634U
#define PARF_ATU_BASE_HI        0x0638U
#define PARF_DEVICE_TYPE        0x1000U
#define PARF_SID_HASH_BASE      0x2000U
#define PARF_SID_BYPASS         0x2C00U

/* DesignWare DBI offsets */
#define DBI_COMMAND             0x0004U
#define DBI_BUS_NUMBERS         0x0018U
#define DBI_MEM_BASE_LIMIT      0x0020U
#define DBI_LINK_CTRL_STAT      0x0080U
#define DBI_PORT_DEBUG0         0x0728U
#define DBI_PORT_DEBUG1         0x072CU

/* SPMI v7 offsets (verified from BootResetCore.h: BR_OBS_APID_STRIDE=0x20, BR_CHNL_APID_STRIDE=0x1000) */
#define SPMI_FEATURES           0x0004U
#define SPMI_APID_MAP           0x2000U
#define SPMI_CNFG_OWNER         0x0000U
#define SPMI_OBS_STRIDE         0x0020U
#define SPMI_CHN_STRIDE         0x1000U
#define SPMI_PPID_SLEEPCLK      0x0BAU

#define WIFI_DMA_SEG_SIZE       (128U * 1024U)
#define WIFI_DMA_SBL_SIZE       (512U * 1024U)
#define WIFI_DMA_MAX_SEGS       56U
#define WIFI_POOL_TAG           0x30353837U /* '7850' */

typedef struct _WCN7850_EXT {
    PDEVICE_OBJECT lower_dev;
    PDEVICE_OBJECT pdo;
    volatile LONG  stopping;
    PVOID          worker_obj;
    ULONG          pci_id;
    ULONG          stage;
    ULONG          mhi_ee;
    ULONG          mhi_state;
    BOOLEAN        link_up;
    BOOLEAN        mission_mode;
} WCN7850_EXT;

static WINSHENG_KLOG g_WifiLog;
static const WCHAR   g_WifiLogPath[] = L"\\??\\C:\\Users\\Public\\winsheng_wifi.log";
static uint8_t       g_CmdDbCopy[0x20000U];

static void wifi_sleep_ms(uint32_t ms) {
    LARGE_INTEGER iv;
    iv.QuadPart = -10000LL * (LONGLONG)ms;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &iv);
}

static void wifi_cache_clean_inv(const void *va, size_t len) {
    uintptr_t p = ((uintptr_t)va) & ~(uintptr_t)63U;
    uintptr_t end = (uintptr_t)va + len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
        p += 64U;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static volatile void *wifi_map(uint64_t pa, size_t sz) {
    PHYSICAL_ADDRESS p;
    p.QuadPart = (LONGLONG)pa;
    return MmMapIoSpace(p, sz, MmNonCached);
}

static BOOLEAN spmi_obs_rd8(volatile void *obs, uint32_t apid, uint8_t reg, uint8_t *out) {
    uint32_t base = apid * SPMI_OBS_STRIDE;
    mmio_write32(obs, base + 0x00U, (1U << 27) | ((uint32_t)reg << 4));
    for (uint32_t i = 0; i < 1000U; i++) {
        uint32_t st = mmio_read32(obs, base + 0x08U);
        if (st & 1U) {
            if (st & 0xEU) return FALSE;
            *out = (uint8_t)(mmio_read32(obs, base + 0x18U) & 0xFFU);
            return TRUE;
        }
        KeStallExecutionProcessor(2);
    }
    return FALSE;
}

static BOOLEAN spmi_chn_wr8(volatile void *chn, uint32_t apid, uint8_t reg, uint8_t val) {
    uint32_t base = apid * SPMI_CHN_STRIDE;
    mmio_write32(chn, base + 0x10U, (uint32_t)val);
    mmio_write32(chn, base + 0x00U, ((uint32_t)reg << 4));
    for (uint32_t i = 0; i < 1000U; i++) {
        uint32_t st = mmio_read32(chn, base + 0x08U);
        if (st & 1U) return (st & 0xEU) == 0U;
        KeStallExecutionProcessor(2);
    }
    return FALSE;
}

static void wifi_enable_sleep_clk_and_rails(void) {
    /* 1. Enable PMK8550 GPIO3 32kHz sleep clock if needed */
    volatile void *core = wifi_map(SM8550_PA_SPMI_CORE, 0x4000U);
    volatile void *cnfg = wifi_map(SM8550_PA_SPMI_CNFG, 0x4000U);
    volatile void *obs  = wifi_map(SM8550_PA_SPMI_OBSRVR, 0x80000U);
    volatile void *chn  = wifi_map(SM8550_PA_SPMI_CHNLS, 0x400000U);
    if (core && cnfg && obs && chn) {
        uint32_t ver = mmio_read32(core, 0x00U);
        uint32_t apids = mmio_read32(core, SPMI_FEATURES) & 0x7FFU;
        int found_apid = -1, owner = -1;
        if ((ver & 0xF0000000U) == 0x70000000U && apids > 0U && apids <= 1024U) {
            for (uint32_t i = 0; i < apids; i++) {
                uint32_t m = mmio_read32(core, SPMI_APID_MAP + 4U * i);
                if (!m || (((m >> 8) & 0xFFFU) != SPMI_PPID_SLEEPCLK)) continue;
                int o = (int)(mmio_read32(cnfg, SPMI_CNFG_OWNER + 4U * i) & 7U);
                if (found_apid < 0 || o == 0) { found_apid = (int)i; owner = o; }
            }
        }
        if (found_apid >= 0) {
            uint8_t mode = 0, src = 0, en = 0, sub = 0;
            spmi_obs_rd8(obs, (uint32_t)found_apid, 0x05U, &sub);
            spmi_obs_rd8(obs, (uint32_t)found_apid, 0x40U, &mode);
            spmi_obs_rd8(obs, (uint32_t)found_apid, 0x44U, &src);
            spmi_obs_rd8(obs, (uint32_t)found_apid, 0x46U, &en);
            if (!((en & 0x80U) && ((mode & 3U) == 1U) && ((src & 0xFU) == 2U)) && owner == 0 && sub >= 0x10U && sub <= 0x13U) {
                spmi_chn_wr8(chn, (uint32_t)found_apid, 0x42U, 5U);
                spmi_chn_wr8(chn, (uint32_t)found_apid, 0x41U, 0U);
                spmi_chn_wr8(chn, (uint32_t)found_apid, 0x44U, 2U);
                spmi_chn_wr8(chn, (uint32_t)found_apid, 0x40U, 1U);
                spmi_chn_wr8(chn, (uint32_t)found_apid, 0x46U, 0x80U);
                klog_str(&g_WifiLog, "[PMU] PMK8550 GPIO3 32kHz sleep clock enabled\r\n");
            } else {
                klog_str(&g_WifiLog, "[PMU] PMK8550 GPIO3 sleep clock already active (owner=");
                klog_i32(&g_WifiLog, owner);
                klog_str(&g_WifiLog, ")\r\n");
            }
        }
    }
    if (chn)  MmUnmapIoSpace((PVOID)chn, 0x400000U);
    if (obs)  MmUnmapIoSpace((PVOID)obs, 0x80000U);
    if (cnfg) MmUnmapIoSpace((PVOID)cnfg, 0x4000U);
    if (core) MmUnmapIoSpace((PVOID)core, 0x4000U);

    /* 2. Vote 6 WCN7850 PMU rails + SN7 PCIe NoC BCM via RPMh */
    volatile void *dbw = wifi_map(SM8550_PA_CMD_DB, 0x20000U);
    volatile void *rsc = wifi_map(SM8550_PA_APPS_RSC, 0x10000U);
    if (dbw && rsc) {
        for (uint32_t off = 0; off < 0x20000U; off += 4U) {
            uint32_t w = mmio_read32(dbw, off);
            g_CmdDbCopy[off + 0] = (uint8_t)(w & 0xFFU);
            g_CmdDbCopy[off + 1] = (uint8_t)((w >> 8) & 0xFFU);
            g_CmdDbCopy[off + 2] = (uint8_t)((w >> 16) & 0xFFU);
            g_CmdDbCopy[off + 3] = (uint8_t)((w >> 24) & 0xFFU);
        }
        uint32_t drv_id = mmio_read32(rsc, 0x00U);
        QcomRscLayout layout = qcom_rsc_layout(drv_id);
        mmio_write32(rsc, 0x0D00U, 7U);

        static const struct { const char *name; uint32_t mv; } rails[6] = {
            { "smpg5", 850U }, { "ldob15", 1800U }, { "smpg2", 850U },
            { "smpe4", 950U }, { "smpg4", 1300U },  { "smpg6", 1860U }
        };
        uint32_t voted_mask = 0U;
        for (uint32_t i = 0; i < 6U; i++) {
            QcomRpmhResource res;
            if (qcom_cmd_db_find(g_CmdDbCopy, sizeof(g_CmdDbCopy), rails[i].name, &res) != QcomRpmhOk) continue;
            uint32_t addrs[3] = { res.address + 8U, res.address, res.address + 4U };
            uint32_t vals[3]  = { 7U, rails[i].mv, 1U };
            for (uint32_t k = 0; k < 3U; k++) {
                QcomRpmhWrite wrs[16];
                unsigned n = qcom_rpmh_active_request(&layout, 0U, &addrs[k], &vals[k], 1U, wrs, 16U);
                for (unsigned j = 0; j < n; j++) mmio_write32(rsc, 0x0D00U + wrs[j].offset, wrs[j].value);
                wifi_sleep_ms(2U);
                unsigned m = qcom_rpmh_finish(&layout, 0U, wrs, 16U);
                for (unsigned j = 0; j < m; j++) mmio_write32(rsc, 0x0D00U + wrs[j].offset, wrs[j].value);
            }
            voted_mask |= (1U << i);
        }
        QcomRpmhResource bcm;
        uint32_t bcm_ok = 0U;
        if (qcom_cmd_db_find(g_CmdDbCopy, sizeof(g_CmdDbCopy), "SN7", &bcm) == QcomRpmhOk) {
            uint32_t vote = 0x400U;
            if (bcm.level_count >= 3U && (bcm.levels[0] | ((uint32_t)bcm.levels[1] << 16)) && bcm.levels[2]) {
                uint64_t unit = (uint64_t)bcm.levels[0] | ((uint64_t)bcm.levels[1] << 16);
                uint64_t scaled = (2000000ULL * bcm.levels[2] + 15ULL) / 16ULL;
                uint64_t x = (scaled * 1000ULL + unit - 1ULL) / unit;
                vote = (x < 1ULL) ? 1U : ((x > 0x3FFFULL) ? 0x3FFFU : (uint32_t)x);
            }
            uint32_t addr = bcm.address;
            uint32_t val = (1U << 30) | (1U << 29) | (vote << 14) | vote;
            QcomRpmhWrite wrs[16];
            unsigned n = qcom_rpmh_active_request(&layout, 0U, &addr, &val, 1U, wrs, 16U);
            for (unsigned j = 0; j < n; j++) mmio_write32(rsc, 0x0D00U + wrs[j].offset, wrs[j].value);
            wifi_sleep_ms(2U);
            unsigned m = qcom_rpmh_finish(&layout, 0U, wrs, 16U);
            for (unsigned j = 0; j < m; j++) mmio_write32(rsc, 0x0D00U + wrs[j].offset, wrs[j].value);
            bcm_ok = vote;
        }
        klog_str(&g_WifiLog, "[PMU] RPMh rails_mask="); klog_hex32(&g_WifiLog, voted_mask);
        klog_str(&g_WifiLog, " SN7_vote="); klog_hex32(&g_WifiLog, bcm_ok);
        klog_nl(&g_WifiLog);
        wifi_sleep_ms(20U);
    }
    if (rsc) MmUnmapIoSpace((PVOID)rsc, 0x10000U);
    if (dbw) MmUnmapIoSpace((PVOID)dbw, 0x20000U);
}

static uint8_t pcie_crc8(uint16_t bdf) {
    uint8_t crc = 0U;
    uint8_t bytes[2] = { (uint8_t)(bdf >> 8), (uint8_t)(bdf & 0xFFU) };
    for (unsigned i = 0; i < 2U; i++) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8U; bit++) {
            crc = (crc & 0x80U) ? (uint8_t)((crc << 1) ^ 7U) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

typedef struct _BAR_IO_CTX {
    volatile void *bar;
    uint32_t       win;
} BAR_IO_CTX;

static uint32_t mhi_bar_read(void *ctx, uint32_t reg) {
    return mmio_read32(((BAR_IO_CTX *)ctx)->bar, reg);
}

static void mhi_bar_write(void *ctx, uint32_t reg, uint32_t val) {
    mmio_write32(((BAR_IO_CTX *)ctx)->bar, reg, val);
}

static uint32_t chip_read(BAR_IO_CTX *c, uint32_t off) {
    if (off < 0x80000U) return mmio_read32(c->bar, off);
    uint32_t w = (off >> 19) & 0x3FU;
    if (w != c->win) {
        mmio_write32(c->bar, 0x310CU, 0x40000000U | w);
        (void)mmio_read32(c->bar, 0x310CU);
        c->win = w;
    }
    if (off >= 0x1E0E100U && off <= 0x1E0EFFCU) return mmio_read32(c->bar, (off - 0x1E0E100U) & 0x7FFFFU);
    return mmio_read32(c->bar, 0x80000U + (off & 0x7FFFFU));
}

static void chip_write(BAR_IO_CTX *c, uint32_t off, uint32_t val) {
    if (off < 0x80000U) { mmio_write32(c->bar, off, val); return; }
    uint32_t w = (off >> 19) & 0x3FU;
    if (w != c->win) {
        mmio_write32(c->bar, 0x310CU, 0x40000000U | w);
        (void)mmio_read32(c->bar, 0x310CU);
        c->win = w;
    }
    if (off >= 0x1E0E100U && off <= 0x1E0EFFCU) mmio_write32(c->bar, (off - 0x1E0E100U) & 0x7FFFFU, val);
    else mmio_write32(c->bar, 0x80000U + (off & 0x7FFFFU), val);
}

static void chip_power_up(BAR_IO_CTX *c) {
    c->win = 0xFFFFFFFFU;
    uint32_t v = chip_read(c, 0x1E081B0U);
    for (unsigned i = 0; v != 0x111U && i < 5U; i++) {
        if (v == 0xFFFFFFFFU) wifi_sleep_ms(5U);
        chip_write(c, 0x1E081B0U, 0x111U);
        v = chip_read(c, 0x1E081B0U);
    }
    v = chip_read(c, 0x1E40304U) | 0x10U;
    chip_write(c, 0x1E40304U, v);
    wifi_sleep_ms(5U);
    chip_write(c, 0x1E08228U, 0xFFFFFFFFU);
    v = chip_read(c, 0x1F8031CU) & ~4U;
    chip_write(c, 0x1F8031CU, v);
    chip_write(c, 0x360U, 0U); chip_write(c, 0x368U, 0U);
    chip_write(c, 0x394U, 0U); chip_write(c, 0x39CU, 0U);
    wifi_sleep_ms(10U);
    chip_write(c, 0x1F80504U, 0U);
    wifi_sleep_ms(10U);
    (void)chip_read(c, 0x1F8060CU);
    v = chip_read(c, 0x3008U);
    chip_write(c, 0x3008U, v | 1U); (void)chip_read(c, 0x3008U);
    wifi_sleep_ms(10U);
    chip_write(c, 0x3008U, v & ~1U); (void)chip_read(c, 0x3008U);
    wifi_sleep_ms(10U);
    mmio_write32(c->bar, 0x310CU, 0x40000000U | (c->win == 0xFFFFFFFFU ? 0U : c->win));
    (void)mmio_read32(c->bar, 0x310CU);
    mmio_write32(c->bar, MHI_CTRL, MHI_CTRL_RESET);
    wifi_sleep_ms(10U);
}

static void wifi_put64(volatile void *bar, uint32_t off, uint64_t v) {
    mmio_write32(bar, off, (uint32_t)(v & 0xFFFFFFFFULL));
    mmio_write32(bar, off + 4U, (uint32_t)(v >> 32));
}

static void wifi_program_mhi_contexts(volatile void *bar, uint8_t *ctx_va, uint64_t ctx_pa, uint32_t bar_sz) {
    for (uint32_t i = 0; i < 32768U; i++) ctx_va[i] = 0U;
    const uint32_t kCtx = 44U, kChannels = 128U, kEvents = 2U, kCmdEl = 8U, kEl = 16U;
    const uint32_t ev_len[2] = { 32U * kEl, 256U * kEl };
    const uint32_t ev_off = kChannels * kCtx;
    const uint32_t cmd_off = ev_off + kEvents * kCtx;
    uint32_t cur = (cmd_off + kCtx + 4095U) & ~4095U;

    uint64_t ev_base[2];
    for (uint32_t i = 0; i < kEvents; i++) {
        ev_base[i] = ctx_pa + cur;
        uint32_t at = ev_off + i * kCtx;
        uint32_t w0 = (i == 0U) ? 0U : (1U << 16);
        uint32_t w1 = 1U;
        uint32_t w2 = i + 1U;
        uint64_t len64 = ev_len[i];
        uint64_t wp = ev_base[i] + len64 - kEl;
        *(uint32_t *)(ctx_va + at + 0) = w0;
        *(uint32_t *)(ctx_va + at + 4) = w1;
        *(uint32_t *)(ctx_va + at + 8) = w2;
        *(uint64_t *)(ctx_va + at + 12) = ev_base[i];
        *(uint64_t *)(ctx_va + at + 20) = len64;
        *(uint64_t *)(ctx_va + at + 28) = ev_base[i];
        *(uint64_t *)(ctx_va + at + 36) = wp;
        cur += ev_len[i];
    }
    uint64_t cmd_base = ctx_pa + cur;
    *(uint64_t *)(ctx_va + cmd_off + 12) = cmd_base;
    *(uint64_t *)(ctx_va + cmd_off + 20) = (uint64_t)(kCmdEl * kEl);
    *(uint64_t *)(ctx_va + cmd_off + 28) = cmd_base;
    *(uint64_t *)(ctx_va + cmd_off + 36) = cmd_base;
    wifi_cache_clean_inv(ctx_va, 32768U);

    wifi_put64(bar, 0x58U, ctx_pa);
    wifi_put64(bar, 0x60U, ctx_pa + ev_off);
    wifi_put64(bar, 0x68U, ctx_pa + cmd_off);
    wifi_put64(bar, 0x80U, 0ULL); wifi_put64(bar, 0x88U, 0xFFFFFFFFULL);
    wifi_put64(bar, 0x98U, 0ULL); wifi_put64(bar, 0xA0U, 0xFFFFFFFFULL);
    uint32_t cfg = mmio_read32(bar, 0x10U);
    mmio_write32(bar, 0x10U, (cfg & ~0xFFFF0000U) | (kEvents << 16));
    uint32_t erdb = mmio_read32(bar, 0x20U);
    if (erdb + 8U * kEvents <= bar_sz) {
        for (uint32_t i = 0; i < kEvents; i++) {
            wifi_put64(bar, erdb + 8U * i, ev_base[i] + ev_len[i] - kEl);
        }
    }
}

static void wifi_load_amss_mhi(WCN7850_EXT *ext, volatile void *cfg, volatile void *bar, uint32_t bar_sz) {
    static const WCHAR kAmssPath[] = L"\\??\\C:\\Windows\\System32\\drivers\\ath12k\\WCN7850\\hw2.0\\amss.bin";
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    HANDLE hf = NULL;
    RtlInitUnicodeString(&us, kAmssPath);
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS st = ZwCreateFile(&hf, FILE_READ_DATA | SYNCHRONIZE, &oa, &iosb, NULL,
                               FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
    if (!NT_SUCCESS(st)) {
        klog_str(&g_WifiLog, "[MHI] amss.bin not found (status="); klog_hex32(&g_WifiLog, (uint32_t)st);
        klog_str(&g_WifiLog, ") - PCIe link & BAR0 ready, skipping MHI upload\r\n");
        klog_flush(&g_WifiLog, g_WifiLogPath);
        return;
    }

    FILE_STANDARD_INFORMATION fsi;
    for (size_t i = 0; i < sizeof(fsi); i++) ((uint8_t *)&fsi)[i] = 0;
    st = ZwQueryInformationFile(hf, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    uint32_t fw_size = (NT_SUCCESS(st) && fsi.EndOfFile.QuadPart > 0 && fsi.EndOfFile.QuadPart <= (LONGLONG)(WIFI_DMA_MAX_SEGS * WIFI_DMA_SEG_SIZE))
                       ? (uint32_t)fsi.EndOfFile.QuadPart : 0U;
    if (fw_size < WIFI_DMA_SBL_SIZE) {
        ZwClose(hf);
        klog_str(&g_WifiLog, "[MHI] invalid amss.bin size="); klog_u32(&g_WifiLog, fw_size); klog_nl(&g_WifiLog);
        klog_flush(&g_WifiLog, g_WifiLogPath);
        return;
    }

    uint32_t segs = (fw_size + WIFI_DMA_SEG_SIZE - 1U) / WIFI_DMA_SEG_SIZE;
    uint32_t dma_total = (segs * WIFI_DMA_SEG_SIZE) + 4096U + 32768U + 4096U;
    PHYSICAL_ADDRESS lo, hi, bnd;
    lo.QuadPart = 0;
    hi.QuadPart = 0xFFFFFFFFLL; /* 32-bit DMA limit for WCN7850 */
    bnd.QuadPart = 0;
    uint8_t *dma_va = (uint8_t *)MmAllocateContiguousMemorySpecifyCache(dma_total, lo, hi, bnd, MmCached);
    if (!dma_va) {
        ZwClose(hf);
        klog_str(&g_WifiLog, "[MHI] contiguous 32-bit DMA alloc failed bytes="); klog_u32(&g_WifiLog, dma_total); klog_nl(&g_WifiLog);
        klog_flush(&g_WifiLog, g_WifiLogPath);
        return;
    }
    uint64_t dma_pa = (uint64_t)MmGetPhysicalAddress(dma_va).QuadPart;
    klog_str(&g_WifiLog, "[MHI] amss.bin bytes="); klog_u32(&g_WifiLog, fw_size);
    klog_str(&g_WifiLog, " segs="); klog_u32(&g_WifiLog, segs);
    klog_str(&g_WifiLog, " dma_pa="); klog_hex32(&g_WifiLog, (uint32_t)dma_pa);
    klog_nl(&g_WifiLog);

    uint32_t read_done = 0U;
    while (read_done < fw_size) {
        uint32_t chunk = fw_size - read_done;
        if (chunk > 65536U) chunk = 65536U;
        LARGE_INTEGER off; off.QuadPart = (LONGLONG)read_done;
        iosb.Information = 0;
        st = ZwReadFile(hf, NULL, NULL, NULL, &iosb, dma_va + read_done, chunk, &off, NULL);
        if (!NT_SUCCESS(st) || iosb.Information == 0) break;
        read_done += (uint32_t)iosb.Information;
    }
    ZwClose(hf);
    if (read_done != fw_size) {
        MmFreeContiguousMemorySpecifyCache(dma_va, dma_total, MmCached);
        klog_str(&g_WifiLog, "[MHI] short read="); klog_u32(&g_WifiLog, read_done); klog_nl(&g_WifiLog);
        klog_flush(&g_WifiLog, g_WifiLogPath);
        return;
    }

    uint32_t tbl_off  = segs * WIFI_DMA_SEG_SIZE;
    uint32_t ctx_off  = tbl_off + 4096U;
    uint32_t sink_off = ctx_off + 32768U;
    uint64_t seg_addrs[WIFI_DMA_MAX_SEGS];
    for (uint32_t i = 0; i < segs; i++) seg_addrs[i] = dma_pa + (uint64_t)i * WIFI_DMA_SEG_SIZE;
    uint32_t entries = mhi_bhie_table((MhiBhieEntry *)(dma_va + tbl_off), 4096U / sizeof(MhiBhieEntry),
                                      seg_addrs, fw_size, WIFI_DMA_SEG_SIZE);
    wifi_cache_clean_inv(dma_va, dma_total);

    /* Disable ASPM & route MSI to DMA sink page */
    uint8_t cap = (uint8_t)(mmio_read32(cfg, 0x34U) & 0xFFU);
    uint64_t sink_pa = dma_pa + sink_off;
    for (unsigned g = 0; cap >= 0x40U && g < 48U; g++) {
        uint32_t w = mmio_read32(cfg, cap);
        uint8_t id = (uint8_t)(w & 0xFFU);
        uint8_t next = (uint8_t)((w >> 8) & 0xFFU);
        if (id == 0x10U) {
            uint32_t lc = mmio_read32(cfg, cap + 0x10U);
            mmio_write32(cfg, cap + 0x10U, lc & ~3U);
        } else if (id == 0x05U) {
            BOOLEAN is64 = ((w >> 16) & 0x80U) != 0U;
            mmio_write32(cfg, cap + 4U, (uint32_t)sink_pa);
            if (is64) {
                mmio_write32(cfg, cap + 8U, (uint32_t)(sink_pa >> 32));
                mmio_write32(cfg, cap + 12U, 0U);
            } else {
                mmio_write32(cfg, cap + 8U, 0U);
            }
            mmio_write32(cfg, cap, (w & 0xFFFFU) | ((((w >> 16) & ~0x70U) | 0x21U) << 16));
        }
        cap = next;
    }

    BAR_IO_CTX bio = { bar, 0xFFFFFFFFU };
    chip_power_up(&bio);

    MhiBoot boot;
    uint32_t mhi_space = (bar_sz > 0x100000U) ? 0x100000U : bar_sz;
    MhiIo mio = { mhi_bar_read, mhi_bar_write, &bio, mhi_space };
    if (mhi_boot_open(&boot, &mio) != 0) {
        klog_str(&g_WifiLog, "[MHI] mhi_boot_open failed layout bhi="); klog_hex32(&g_WifiLog, boot.bhi);
        klog_str(&g_WifiLog, " bhie="); klog_hex32(&g_WifiLog, boot.bhie);
        klog_str(&g_WifiLog, " reglen="); klog_hex32(&g_WifiLog, boot.reglen);
        klog_nl(&g_WifiLog);
        klog_flush(&g_WifiLog, g_WifiLogPath);
        MmFreeContiguousMemorySpecifyCache(dma_va, dma_total, MmCached);
        return;
    }
    wifi_program_mhi_contexts(bar, dma_va + ctx_off, dma_pa + ctx_off, bar_sz);
    uint32_t phase = mhi_boot_begin(&boot, 0U, dma_pa, WIFI_DMA_SBL_SIZE,
                                    dma_pa + tbl_off, entries * (uint32_t)sizeof(MhiBhieEntry), 0x5EEDU);
    uint32_t last_phase = phase, since = 0U;
    uint32_t erdb_off = mmio_read32(bar, 0x20U);
    BOOLEAN erdb_rung_m0 = FALSE;
    BOOLEAN bhie_rekicked = FALSE;
    for (unsigned step = 0; step < 3000U && phase != MhiDone && phase != MhiFailed; step++) {
        if (__atomic_load_n(&ext->stopping, __ATOMIC_ACQUIRE)) break;
        if (phase == MhiNeedContexts) {
            wifi_program_mhi_contexts(bar, dma_va + ctx_off, dma_pa + ctx_off, bar_sz);
            phase = mhi_boot_contexts_done(&boot);
        } else {
            phase = mhi_boot_step(&boot);
            if (!erdb_rung_m0 && phase >= MhiWaitSbl && mhi_boot_state(&boot) == MhiStateM0 && erdb_off + 16U <= bar_sz) {
                /* Ring Event Ring doorbells again once device has actually entered M0 (without zeroing ctx) */
                const uint32_t cur_base = ((128U * 44U + 2U * 44U + 44U) + 4095U) & ~4095U;
                uint64_t ev0_wp = dma_pa + ctx_off + cur_base + (32U * 16U) - 16U;
                uint64_t ev1_wp = dma_pa + ctx_off + cur_base + (32U * 16U) + (256U * 16U) - 16U;
                wifi_put64(bar, erdb_off + 0U, ev0_wp);
                wifi_put64(bar, erdb_off + 8U, ev1_wp);
                erdb_rung_m0 = TRUE;
            }
            if (!bhie_rekicked && phase == MhiImageLoading && since == 100U &&
                mhi_bar_read(&bio, boot.bhie + MHI_BHIE_TXVECSTATUS) == 0U) {
                /* SBL may still be arming BHIe IRQ when BHI_EXECENV flips to 1; re-kick TXVECDB once after 500ms */
                mhi_bar_write(&bio, boot.bhie + MHI_BHIE_TXVECADDR_HIGH, (uint32_t)(boot.table_addr >> 32));
                mhi_bar_write(&bio, boot.bhie + MHI_BHIE_TXVECADDR_LOW, (uint32_t)boot.table_addr);
                mhi_bar_write(&bio, boot.bhie + MHI_BHIE_TXVECSIZE, boot.table_size);
                mhi_bar_write(&bio, boot.bhie + MHI_BHIE_TXVECDB, boot.seq);
                bhie_rekicked = TRUE;
            }
        }
        if (phase != last_phase) { last_phase = phase; since = 0U; }
        else if (++since > 1500U) { phase = mhi_boot_timeout(&boot); break; }
        wifi_sleep_ms(5U);
    }

    ext->mhi_ee = mhi_boot_ee(&boot);
    ext->mhi_state = mhi_boot_state(&boot);
    ext->mission_mode = (phase == MhiDone || ext->mhi_ee == MhiEeAmss);
    uint32_t bhist = mhi_bar_read(&bio, boot.bhi + MHI_BHI_STATUS);
    uint32_t txst  = mhi_bar_read(&bio, boot.bhie + MHI_BHIE_TXVECSTATUS);
    uint32_t txlo  = mhi_bar_read(&bio, boot.bhie + MHI_BHIE_TXVECADDR_LOW);
    uint32_t txsz  = mhi_bar_read(&bio, boot.bhie + MHI_BHIE_TXVECSIZE);
    uint32_t txdb  = mhi_bar_read(&bio, boot.bhie + MHI_BHIE_TXVECDB);
    klog_str(&g_WifiLog, "[MHI] result phase="); klog_u32(&g_WifiLog, phase);
    klog_str(&g_WifiLog, " fail_ph="); klog_u32(&g_WifiLog, boot.failed_phase);
    klog_str(&g_WifiLog, " err="); klog_u32(&g_WifiLog, boot.error);
    klog_str(&g_WifiLog, " ee="); klog_u32(&g_WifiLog, ext->mhi_ee);
    klog_str(&g_WifiLog, " state="); klog_u32(&g_WifiLog, ext->mhi_state);
    klog_str(&g_WifiLog, " bhist="); klog_hex32(&g_WifiLog, bhist);
    klog_str(&g_WifiLog, " bhie="); klog_hex32(&g_WifiLog, boot.bhie);
    klog_str(&g_WifiLog, " txst="); klog_hex32(&g_WifiLog, txst);
    klog_str(&g_WifiLog, " txlo="); klog_hex32(&g_WifiLog, txlo);
    klog_str(&g_WifiLog, " txsz="); klog_hex32(&g_WifiLog, txsz);
    klog_str(&g_WifiLog, " txdb="); klog_hex32(&g_WifiLog, txdb);
    klog_str(&g_WifiLog, " seq="); klog_hex32(&g_WifiLog, boot.seq);
    klog_str(&g_WifiLog, " erdb="); klog_hex32(&g_WifiLog, erdb_off);
    klog_str(&g_WifiLog, " mission="); klog_u32(&g_WifiLog, ext->mission_mode ? 1U : 0U);
    klog_nl(&g_WifiLog);
    klog_flush(&g_WifiLog, g_WifiLogPath);

    if (!ext->mission_mode) {
        MmFreeContiguousMemorySpecifyCache(dma_va, dma_total, MmCached);
    }
}

static VOID WifiBringupThread(PVOID Ctx) {
    WCN7850_EXT *ext = (WCN7850_EXT *)Ctx;
    klog_reset(&g_WifiLog);
    klog_str(&g_WifiLog, "=== WinQcomWcn7850 v1.0.8.0 (Mainline PCIe0 + WCN7850 MHI) ===\r\n");
    klog_flush(&g_WifiLog, g_WifiLogPath);

    volatile void *gcc  = wifi_map(SM8550_PA_GCC, 0x80000U);
    volatile void *tlmm = wifi_map(SM8550_PA_TLMM, 0x100000U);
    if (!gcc || !tlmm) {
        klog_str(&g_WifiLog, "[ERR] failed mapping GCC/TLMM\r\n");
        klog_flush(&g_WifiLog, g_WifiLogPath);
        if (tlmm) MmUnmapIoSpace((PVOID)tlmm, 0x100000U);
        if (gcc)  MmUnmapIoSpace((PVOID)gcc, 0x80000U);
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }

    wifi_enable_sleep_clk_and_rails();
    klog_flush(&g_WifiLog, g_WifiLogPath);

    /* TLMM: PERST# low, CLKREQ# fn1, toggle WLAN_EN low -> high */
    sm8550_gpio_write(tlmm, SHENG_GPIO_PCIE0_PERST, FALSE);
    sm8550_gpio_cfg(tlmm, SHENG_GPIO_PCIE0_PERST, 0U, 0U, TLMM_PULL_DOWN, TRUE);
    sm8550_gpio_cfg(tlmm, SHENG_GPIO_PCIE0_CLKREQ, 1U, 0U, TLMM_PULL_UP, FALSE);
    sm8550_gpio_write(tlmm, SHENG_GPIO_WLAN_EN, FALSE);
    sm8550_gpio_cfg(tlmm, SHENG_GPIO_WLAN_EN, 0U, 3U, TLMM_PULL_DOWN, TRUE);
    wifi_sleep_ms(120U);
    sm8550_gpio_write(tlmm, SHENG_GPIO_WLAN_EN, TRUE);
    wifi_sleep_ms(60U);
    ext->stage = 10U;

    /* PCIe0 + PHY GDSCs */
    uint32_t col = mmio_read32(gcc, GCC_COLLAPSE);
    mmio_write32(gcc, GCC_COLLAPSE, col & ~((1U << 0) | (1U << 3)));
    for (unsigned i = 0; i < 200U; i++) {
        if ((mmio_read32(gcc, GCC_PCIE0_GDSC) & (1U << 31)) &&
            (mmio_read32(gcc, GCC_PCIE0_PHY_GDSC) & (1U << 31))) break;
        KeStallExecutionProcessor(10);
    }
    uint32_t gdsc_ok = ((mmio_read32(gcc, GCC_PCIE0_GDSC) >> 31) & 1U) |
                       (((mmio_read32(gcc, GCC_PCIE0_PHY_GDSC) >> 31) & 1U) << 1);
    klog_str(&g_WifiLog, "[GCC] GDSCs="); klog_u32(&g_WifiLog, gdsc_ok); klog_nl(&g_WifiLog);
    klog_flush(&g_WifiLog, g_WifiLogPath);
    if (gdsc_ok != 3U) goto out_done;
    ext->stage = 11U;

    /* RCGs, Pipe Mux (TCXO=2), Branch Votes, TCSR CLKREF, verify branch halts BEFORE touching PARF/DBI/PHY! */
    mmio_write32(gcc, GCC_PCIE0_AUX_RCG + 4U, 0U);
    mmio_write32(gcc, GCC_PCIE0_AUX_RCG, mmio_read32(gcc, GCC_PCIE0_AUX_RCG) | 1U);
    mmio_write32(gcc, GCC_PCIE0_RCHNG_RCG + 4U, (6U << 8) | 5U);
    mmio_write32(gcc, GCC_PCIE0_RCHNG_RCG, mmio_read32(gcc, GCC_PCIE0_RCHNG_RCG) | 1U);
    KeStallExecutionProcessor(500);
    mmio_write32(gcc, GCC_PCIE0_PIPE_MUX, (mmio_read32(gcc, GCC_PCIE0_PIPE_MUX) & ~3U) | 2U);
    mmio_write32(gcc, GCC_VOTE_8, mmio_read32(gcc, GCC_VOTE_8) | GCC_VOTE8_BITS);
    mmio_write32(gcc, GCC_VOTE_0, mmio_read32(gcc, GCC_VOTE_0) | GCC_VOTE0_BITS);

    volatile void *clkref = wifi_map(PA_TCSR_CLKREF, 0x1000U);
    if (clkref) {
        mmio_write32(clkref, 0x100U, mmio_read32(clkref, 0x100U) | 1U);
        MmUnmapIoSpace((PVOID)clkref, 0x1000U);
    }
    KeStallExecutionProcessor(200);
    static const uint32_t kBranches[10] = {
        0x6B020U, 0x6B02CU, 0x6B038U, 0x6B03CU, 0x6B048U,
        0x6B01CU, 0x10030U, 0x1003CU, 0x1004CU, 0x6B054U
    };
    uint32_t off_mask = 0U;
    for (unsigned i = 0; i < 10U; i++) {
        if (mmio_read32(gcc, kBranches[i]) & (1U << 31)) off_mask |= (1U << i);
    }
    klog_str(&g_WifiLog, "[GCC] branches_off="); klog_hex32(&g_WifiLog, off_mask); klog_nl(&g_WifiLog);
    klog_flush(&g_WifiLog, g_WifiLogPath);
    if (off_mask & ~(1U << 4)) goto out_done; /* Never touch PARF/DBI if clocks are off! */

    mmio_write32(gcc, GCC_PCIE0_BCR, mmio_read32(gcc, GCC_PCIE0_BCR) | 1U); KeStallExecutionProcessor(1000);
    mmio_write32(gcc, GCC_PCIE0_BCR, mmio_read32(gcc, GCC_PCIE0_BCR) & ~1U); KeStallExecutionProcessor(1000);
    mmio_write32(gcc, GCC_PCIE0_PHY_BCR, mmio_read32(gcc, GCC_PCIE0_PHY_BCR) | 1U); KeStallExecutionProcessor(1000);
    mmio_write32(gcc, GCC_PCIE0_PHY_BCR, mmio_read32(gcc, GCC_PCIE0_PHY_BCR) & ~1U); KeStallExecutionProcessor(1000);
    ext->stage = 12U;
    klog_str(&g_WifiLog, "[GCC] resets OK -> mapping PARF/DBI/PHY\r\n");
    klog_flush(&g_WifiLog, g_WifiLogPath);

    /* PARF 2.7.0 + DBI + QMP v5 PHY */
    volatile void *parf = wifi_map(PA_PCIE0_PARF, 0x3000U);
    volatile void *dbi  = wifi_map(PA_PCIE0_DBI, 0x1000U);
    volatile void *phy  = wifi_map(PA_PCIE0_PHY, 0x2000U);
    if (!parf || !dbi || !phy) {
        if (phy)  MmUnmapIoSpace((PVOID)phy, 0x2000U);
        if (dbi)  MmUnmapIoSpace((PVOID)dbi, 0x1000U);
        if (parf) MmUnmapIoSpace((PVOID)parf, 0x3000U);
        goto out_done;
    }

    mmio_write32(parf, PARF_DEVICE_TYPE, 4U);
    mmio_write32(parf, PARF_PHY_CTRL, mmio_read32(parf, PARF_PHY_CTRL) & ~1U);
    mmio_write32(parf, PARF_DBI_BASE, (uint32_t)PA_PCIE0_DBI);
    mmio_write32(parf, PARF_DBI_BASE_HI, 0U);
    mmio_write32(parf, PARF_ATU_BASE, (uint32_t)PA_PCIE0_ATU);
    mmio_write32(parf, PARF_ATU_BASE_HI, 0U);
    mmio_write32(parf, PARF_SLV_SPACE, 0U);
    mmio_write32(parf, PARF_SLV_SPACE_HI, 0x80000000U);
    mmio_write32(parf, PARF_SYS_CTRL, mmio_read32(parf, PARF_SYS_CTRL) & ~(1U << 29));
    mmio_write32(parf, PARF_MHI_CLK_RST, mmio_read32(parf, PARF_MHI_CLK_RST) | (1U << 4));
    mmio_write32(parf, PARF_PM_CTRL, mmio_read32(parf, PARF_PM_CTRL) & ~(1U << 5));
    mmio_write32(parf, PARF_AXI_HALT, mmio_read32(parf, PARF_AXI_HALT) | (1U << 31));
    ext->stage = 13U;

    /* QMP PHY tables (both lanes) */
    mmio_write32(phy, WIFI_PHY_POWER_DOWN_CTRL, mmio_read32(phy, WIFI_PHY_POWER_DOWN_CTRL) | 3U);
    for (size_t i = 0; i < sizeof(g_WifiPhySerdes)/sizeof(g_WifiPhySerdes[0]); i++)
        mmio_write32(phy, g_WifiPhySerdes[i].offset, g_WifiPhySerdes[i].value);
    for (size_t i = 0; i < sizeof(g_WifiPhyTx)/sizeof(g_WifiPhyTx[0]); i++) {
        mmio_write32(phy, g_WifiPhyTx[i].offset, g_WifiPhyTx[i].value);
        mmio_write32(phy, g_WifiPhyTx[i].offset + WIFI_PHY_TX2_DELTA, g_WifiPhyTx[i].value);
    }
    for (size_t i = 0; i < sizeof(g_WifiPhyRx)/sizeof(g_WifiPhyRx[0]); i++) {
        mmio_write32(phy, g_WifiPhyRx[i].offset, g_WifiPhyRx[i].value);
        mmio_write32(phy, g_WifiPhyRx[i].offset + WIFI_PHY_RX2_DELTA, g_WifiPhyRx[i].value);
    }
    for (size_t i = 0; i < sizeof(g_WifiPhyPcs)/sizeof(g_WifiPhyPcs[0]); i++)
        mmio_write32(phy, g_WifiPhyPcs[i].offset, g_WifiPhyPcs[i].value);
    for (size_t i = 0; i < sizeof(g_WifiPhyPcsMisc)/sizeof(g_WifiPhyPcsMisc[0]); i++)
        mmio_write32(phy, g_WifiPhyPcsMisc[i].offset, g_WifiPhyPcsMisc[i].value);

    mmio_write32(gcc, GCC_PCIE0_PIPE_MUX, mmio_read32(gcc, GCC_PCIE0_PIPE_MUX) & ~3U);
    mmio_write32(phy, WIFI_PHY_SW_RESET, mmio_read32(phy, WIFI_PHY_SW_RESET) & ~1U);
    mmio_write32(phy, WIFI_PHY_START_CTRL, mmio_read32(phy, WIFI_PHY_START_CTRL) | 3U);
    KeStallExecutionProcessor(1000);

    BOOLEAN phy_ready = FALSE;
    for (unsigned p = 0; p < 200U; p++) {
        if ((mmio_read32(phy, WIFI_PHY_PCS_STATUS1) & (1U << 6)) == 0U) { phy_ready = TRUE; break; }
        KeStallExecutionProcessor(100);
    }
    uint32_t pcs_st = mmio_read32(phy, WIFI_PHY_PCS_STATUS1);
    MmUnmapIoSpace((PVOID)phy, 0x2000U);
    klog_str(&g_WifiLog, "[PHY] ready="); klog_u32(&g_WifiLog, phy_ready ? 1U : 0U);
    klog_str(&g_WifiLog, " pcs_status1="); klog_hex32(&g_WifiLog, pcs_st);
    klog_nl(&g_WifiLog);
    if (!phy_ready) { MmUnmapIoSpace((PVOID)dbi, 0x1000U); MmUnmapIoSpace((PVOID)parf, 0x3000U); goto out_done; }

    /* CRC-8 SID hash: BDF 0x0100 -> offset 1 (SID 0x1401) */
    for (uint32_t i = 0; i < 256U; i++) mmio_write32(parf, PARF_SID_HASH_BASE + 4U * i, 0U);
    mmio_write32(parf, PARF_SID_BYPASS, mmio_read32(parf, PARF_SID_BYPASS) & ~1U);
    uint8_t h = pcie_crc8(0x0100U);
    mmio_write32(parf, PARF_SID_HASH_BASE + 4U * h, (0x0100U << 16) | (1U << 8));

    /* Root Port setup & PERST# release */
    mmio_write32(dbi, DBI_BUS_NUMBERS, 0x00010100U);
    mmio_write32(dbi, DBI_COMMAND, mmio_read32(dbi, DBI_COMMAND) | 0x6U);
    ext->stage = 14U;
    wifi_sleep_ms(100U);
    sm8550_gpio_write(tlmm, SHENG_GPIO_PCIE0_PERST, TRUE);
    KeStallExecutionProcessor(1000);
    ext->stage = 15U;

    mmio_write32(parf, PARF_LTSSM, mmio_read32(parf, PARF_LTSSM) | (1U << 8));
    unsigned link_ms = 0U;
    for (; link_ms < 800U; link_ms++) {
        uint32_t d1 = mmio_read32(dbi, DBI_PORT_DEBUG1);
        uint32_t d0 = mmio_read32(dbi, DBI_PORT_DEBUG0);
        if ((d1 & (1U << 4)) && ((d0 & 0x3FU) == 0x11U)) break;
        wifi_sleep_ms(1U);
    }
    uint32_t dbg0 = mmio_read32(dbi, DBI_PORT_DEBUG0);
    uint32_t dbg1 = mmio_read32(dbi, DBI_PORT_DEBUG1);
    uint32_t lnk  = mmio_read32(dbi, DBI_LINK_CTRL_STAT);
    klog_str(&g_WifiLog, "[PCIE] link_ms="); klog_u32(&g_WifiLog, link_ms);
    klog_str(&g_WifiLog, " dbg0="); klog_hex32(&g_WifiLog, dbg0);
    klog_str(&g_WifiLog, " dbg1="); klog_hex32(&g_WifiLog, dbg1);
    klog_str(&g_WifiLog, " link="); klog_hex32(&g_WifiLog, lnk);
    klog_nl(&g_WifiLog);
    klog_flush(&g_WifiLog, g_WifiLogPath);

    if (link_ms < 800U) {
        ext->stage = 16U;
        volatile void *atu = wifi_map(PA_PCIE0_ATU, 0x1000U);
        volatile void *cfg = wifi_map(PA_PCIE0_CFG, 0x1000U);
        if (atu && cfg) {
            /* Outbound iATU Region 0: Type 0 CFG -> Bus 1 Dev 0 */
            mmio_write32(atu, 0x08U, (uint32_t)PA_PCIE0_CFG);
            mmio_write32(atu, 0x0CU, 0U);
            mmio_write32(atu, 0x10U, (uint32_t)(PA_PCIE0_CFG + 0xFFFFFU));
            mmio_write32(atu, 0x20U, 0U);
            mmio_write32(atu, 0x14U, (1U << 24));
            mmio_write32(atu, 0x18U, 0U);
            mmio_write32(atu, 0x00U, 0x4U);
            mmio_write32(atu, 0x04U, (1U << 31));
            KeStallExecutionProcessor(50);

            ext->pci_id = mmio_read32(cfg, 0x00U);
            ext->link_up = ((ext->pci_id & 0xFFFFU) == WCN7850_VENDOR_ID);
            klog_str(&g_WifiLog, "[EP] VID:DID="); klog_hex32(&g_WifiLog, ext->pci_id);
            klog_str(&g_WifiLog, " wcn7850="); klog_u32(&g_WifiLog, ext->link_up ? 1U : 0U);
            klog_nl(&g_WifiLog);

            if (ext->link_up) {
                ext->stage = 17U;
                /* Outbound iATU Region 1: MEM window 0x60300000..0x63FFFFFF */
                mmio_write32(atu, 0x208U, (uint32_t)PA_PCIE0_MEM);
                mmio_write32(atu, 0x20CU, 0U);
                mmio_write32(atu, 0x210U, (uint32_t)(PA_PCIE0_MEM + SZ_PCIE0_MEM - 1U));
                mmio_write32(atu, 0x220U, 0U);
                mmio_write32(atu, 0x214U, (uint32_t)PA_PCIE0_MEM);
                mmio_write32(atu, 0x218U, 0U);
                mmio_write32(atu, 0x200U, 0x0U);
                mmio_write32(atu, 0x204U, (1U << 31));
                KeStallExecutionProcessor(50);

                mmio_write32(dbi, DBI_MEM_BASE_LIMIT,
                    ((uint32_t)(PA_PCIE0_MEM + SZ_PCIE0_MEM - 1U) & 0xFFF00000U) |
                    (((uint32_t)PA_PCIE0_MEM >> 16) & 0xFFF0U));

                uint32_t saved = mmio_read32(cfg, 0x10U);
                mmio_write32(cfg, 0x10U, 0xFFFFFFFFU);
                uint32_t mask = mmio_read32(cfg, 0x10U);
                mmio_write32(cfg, 0x10U, saved);
                uint32_t bar_sz = (~(mask & ~0xFU)) + 1U;
                if ((mask & ~0xFU) && bar_sz > 0U && bar_sz <= SZ_PCIE0_MEM) {
                    uint32_t bar_pa = (uint32_t)((PA_PCIE0_MEM + bar_sz - 1U) & ~(uint64_t)(bar_sz - 1U));
                    mmio_write32(cfg, 0x10U, bar_pa | (mask & 0xFU));
                    if ((mask & 6U) == 4U) mmio_write32(cfg, 0x14U, 0U);
                    mmio_write32(cfg, 0x04U, (mmio_read32(cfg, 0x04U) & 0xFFFFU) | 0x6U);

                    uint32_t map_sz = (bar_sz < 0x200000U) ? bar_sz : 0x200000U;
                    volatile void *bar = wifi_map(bar_pa, map_sz);
                    if (bar) {
                        uint32_t reglen = mmio_read32(bar, 0x00U);
                        uint32_t mhiver = mmio_read32(bar, 0x08U);
                        uint32_t bhioff = mmio_read32(bar, 0x28U);
                        uint32_t mhist  = mmio_read32(bar, 0x48U);
                        klog_str(&g_WifiLog, "[BAR0] pa="); klog_hex32(&g_WifiLog, bar_pa);
                        klog_str(&g_WifiLog, " sz="); klog_hex32(&g_WifiLog, bar_sz);
                        klog_str(&g_WifiLog, " reglen="); klog_hex32(&g_WifiLog, reglen);
                        klog_str(&g_WifiLog, " mhiver="); klog_hex32(&g_WifiLog, mhiver);
                        klog_str(&g_WifiLog, " bhioff="); klog_hex32(&g_WifiLog, bhioff);
                        klog_str(&g_WifiLog, " mhist="); klog_hex32(&g_WifiLog, mhist);
                        klog_nl(&g_WifiLog);
                        klog_flush(&g_WifiLog, g_WifiLogPath);

                        wifi_load_amss_mhi(ext, cfg, bar, map_sz);
                        MmUnmapIoSpace((PVOID)bar, map_sz);
                    }
                }
            }
        }
        if (cfg) MmUnmapIoSpace((PVOID)cfg, 0x1000U);
        if (atu) MmUnmapIoSpace((PVOID)atu, 0x1000U);
    }

    MmUnmapIoSpace((PVOID)dbi, 0x1000U);
    MmUnmapIoSpace((PVOID)parf, 0x3000U);

out_done:
    klog_flush(&g_WifiLog, g_WifiLogPath);
    MmUnmapIoSpace((PVOID)tlmm, 0x100000U);
    MmUnmapIoSpace((PVOID)gcc, 0x80000U);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS WcnPower(PDEVICE_OBJECT Dev, PIRP Irp) {
    WCN7850_EXT *ext = (WCN7850_EXT *)Dev->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(ext->lower_dev, Irp);
}

static NTSTATUS WcnSysCtrl(PDEVICE_OBJECT Dev, PIRP Irp) {
    WCN7850_EXT *ext = (WCN7850_EXT *)Dev->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->lower_dev, Irp);
}

static NTSTATUS WcnPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
    WCN7850_EXT *ext = (WCN7850_EXT *)Dev->DeviceExtension;
    PIO_STACK_LOCATION sl = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sl->MinorFunction;

    if (minor == IRP_MN_START_DEVICE) {
        NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;
        if (IoForwardIrpSynchronously(ext->lower_dev, Irp)) {
            st = Irp->IoStatus.Status;
            if (NT_SUCCESS(st) && !ext->worker_obj) {
                HANDLE hThread = NULL;
                __atomic_store_n(&ext->stopping, 0, __ATOMIC_RELEASE);
                if (NT_SUCCESS(PsCreateSystemThread(&hThread, 0x1FFFFFU, NULL, NULL, NULL, WifiBringupThread, ext))) {
                    (void)ObReferenceObjectByHandle(hThread, 0x1FFFFFU, NULL, KernelMode, &ext->worker_obj, NULL);
                    ZwClose(hThread);
                }
            }
        }
        Irp->IoStatus.Status = st;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }
    if (minor == IRP_MN_STOP_DEVICE || minor == IRP_MN_SURPRISE_REMOVAL || minor == IRP_MN_REMOVE_DEVICE) {
        __atomic_store_n(&ext->stopping, 1, __ATOMIC_RELEASE);
        if (ext->worker_obj) {
            LARGE_INTEGER to; to.QuadPart = -50000000LL;
            (void)KeWaitForSingleObject(ext->worker_obj, Executive, KernelMode, FALSE, &to);
            ObDereferenceObject(ext->worker_obj);
            ext->worker_obj = NULL;
        }
        if (minor == IRP_MN_REMOVE_DEVICE) {
            PDEVICE_OBJECT lower = ext->lower_dev;
            Irp->IoStatus.Status = STATUS_SUCCESS;
            IoSkipCurrentIrpStackLocation(Irp);
            NTSTATUS st = IoCallDriver(lower, Irp);
            IoDetachDevice(lower);
            IoDeleteDevice(Dev);
            return st;
        }
        Irp->IoStatus.Status = STATUS_SUCCESS;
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
    ext->pdo = Pdo;
    ext->lower_dev = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (!ext->lower_dev) { IoDeleteDevice(fdo); return STATUS_UNSUCCESSFUL; }
    fdo->Flags |= DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID WcnUnload(PDRIVER_OBJECT DriverObject) { (void)DriverObject; }

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath) {
    (void)RegistryPath;
    DriverObject->DriverUnload = WcnUnload;
    DriverObject->DriverExtension->AddDevice = WcnAddDevice;
    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++) DriverObject->MajorFunction[i] = WcnDispatch;
    DriverObject->MajorFunction[IRP_MJ_POWER] = WcnPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = WcnSysCtrl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = WcnPnp;
    return STATUS_SUCCESS;
}
