/*
 * Qualcomm MSM8998 / APQ8098 (Meta Quest 1) machine with HLE PBL.
 *
 * Loads a real XBL ELF (e.g. xbl.img) at its linked VA addresses and starts
 * execution at the ELF entry point, modelling the minimal PBL-provided state.
 * MMIO stubs expose the MSM8998 GCC/QFPROM/IMEM cookie/USB30/UFS/QTimer/GIC
 * register windows discovered from xbl.img's built-in device table.
 *
 * Cache accuracy: USB DMA writes go straight to RAM without invalidating TCG
 * translation blocks (stale icache), while guest IC IALLU / DC CIVAC ops
 * invalidate TCG TBs (see target/arm/helper.c patch).  This reproduces the
 * real MSM8998 DMA/instruction-cache coherency behaviour.
 *
 * This machine is a research HLE environment; no real hardware is touched.
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "hw/arm/boot.h"
#include "hw/boards.h"
#include "hw/arm/machines-qom.h"
#include "hw/intc/arm_gic.h"
#include "hw/char/pl011.h"
#include "chardev/char.h"
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "hw/sysbus.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "cpu.h"
#include "target/arm/internals.h"
#include "exec/watchpoint.h"
#include "exec/translation-block.h"
#include "system/reset.h"
#include "system/system.h"
#include "net/net.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "elf.h"
#include "ui/console.h"

#define TYPE_MSM8998_MACHINE "msm8998-machine"
#define MSM8998_MACHINE(obj) OBJECT_CHECK(MSM8998State, (obj), TYPE_MSM8998_MACHINE)

/* Physical map (from xbl.img device table) */
#define MSM8998_DDR_BASE      0x80000000ULL
#define MSM8998_DDR_SIZE      (3 * GiB)
#define MSM8998_IMEM_BASE     0x14000000ULL   /* alias/OCIMEM window 0x14000000-0x147fffff */
#define MSM8998_IMEM_SIZE     (16 * MiB)
#define MSM8998_BOOT_CONFIG   0x00070000ULL
#define MSM8998_GCC_BASE      0x00100000ULL
#define MSM8998_SEC_CTRL      0x00780000ULL
#define MSM8998_PRNG_BASE     0x00790000ULL
#define MSM8998_UFS_BASE      0x01DA0000ULL
#define MSM8998_CRYPTO_BASE   0x01DC0000ULL
#define MSM8998_TLMM_BASE     0x03400000ULL
#define MSM8998_USB30_BASE    0x0A800000ULL
#define MSM8998_APCS_CC       0x17800000ULL
#define MSM8998_QTIMER_BASE   0x17900000ULL
#define MSM8998_GICD_BASE     0x17A00000ULL
#define MSM8998_GICR_BASE     0x17B00000ULL
#define MSM8998_LOG_BUFFER    0x9FFF7000ULL
#define MSM8998_INFO_BLK      0x9FFFF000ULL

typedef struct MSM8998State {
    MachineState parent;
    ARMCPU *cpu;
    MemoryRegion ddr;
    MemoryRegion imem;
    MemoryRegion iomem, iomem2, iomem3;
    DeviceState *gic;
    QEMUTimer *timer;
    uint64_t entry;
    char *abl_pe;
    bool fastboot_harness;
    bool pbl_handoff;
    bool pbl_loaded;
    uint32_t qtimer_ctrl;
    uint32_t qtimer_reload;
    int64_t qtimer_start_ns;
    char *abl_flash;
    char *fb_chardev;
    char *pbl_bootrom;
    char *emmc_image;
    QemuConsole *con;
    DisplaySurface *ds;
    QEMUTimer *gfx_timer;
    hwaddr fb_addr;
    uint32_t fb_width, fb_height;
} MSM8998State;

/* GCC clock-controller register file (0x100000..0x1B0000) */
static uint32_t msm8998_gcc_regs[0xB0000 / 4];
static bool msm8998_gcc_start[0xB0000 / 4];
static GHashTable *msm8998_mmio_regs;

/* -------------------------------------------------------------------------
 * HLE MMIO block: reads return "ready / all clocks enabled / fuses unlocked"
 * values; writes are logged with -d msm8998.  Unhandled accesses fault so we
 * can iteratively discover what XBL/ABL really needs.
 * ------------------------------------------------------------------------- */
static uint64_t msm8998_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t off = addr;
    /* GCC clock controller (0x100000..0x1B0000): backed register file.
     * PBL's pbl_fn_30BB5C/30BCCC programs a clock and reads back bit0
     * (enabled), bit2 (reset deasserted) and bit30 (ready). */
    if (off >= 0x00100000ULL && off < 0x001B0000ULL) {
        uint32_t idx = (off - 0x00100000ULL) >> 2;
        uint32_t v = msm8998_gcc_regs[idx] & ~0x80000000U;
        if (msm8998_gcc_start[idx]) {
            v &= ~1U;   /* self-clearing CMD_START bit */
            msm8998_gcc_start[idx] = false;
        }
        if (idx == 0 && (msm8998_gcc_regs[0x2C / 4] & 1))
            v |= 5 | 0x40000000U;
        return v;
    }
    /* BOOT_CONFIG / QFPROM: return a plausible chip ID + unlocked secure fuse */
    if (off >= 0x00070000ULL && off < 0x00080000ULL) {
        switch (off - 0x00070000ULL) {
        case 0x00: return 0x00000000ULL;   /* raw fuse row 0 */
        case 0x28: return 0x000620E1ULL;   /* HWID / chip id */
        default:   return 0x0ULL;
        }
    }
    /* SECURITY CONTROL / TZ / QFPROM shadow */
    if (off >= 0x00780000ULL && off < 0x00790000ULL) {
        if (off == 0x786070ULL) return 0x42ULL;  /* cold boot + eMMC/SDCC */
        return 0x0ULL;
    }
    if (off >= 0x00790000ULL && off < 0x007A0000ULL)
        return 0x02000001ULL;   /* PRNG bit25 ready + bit0 data, bit26 not-error */
    /* IMEM cookie base 0x146BF000: magic that XBL checks */
    if (off >= 0x146BF000ULL && off < 0x146C0000ULL) {
        switch (off - 0x146BF000ULL) {
        case 0x00: return 0x00000000ULL;
        case 0x04: return 0x00000001ULL;
        case 0x08: return 0x000620E1ULL;
        default:   return 0x0ULL;
        }
    }
    /* APCS / QTIMER */
    if (off >= 0x17800000ULL && off < 0x17900000ULL) return 0x1ULL;
    if (off >= 0x17900000ULL && off < 0x17930000ULL) {
        MSM8998State *m = MSM8998_MACHINE(current_machine);
        if (off == 0x17921028ULL || off == 0x17923028ULL) return m->qtimer_reload;
        if (off == 0x1792102CULL || off == 0x1792302CULL) {
            uint32_t c = m->qtimer_ctrl & 6;
            if ((m->qtimer_ctrl & 1) &&
                qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - m->qtimer_start_ns > 10000)
                c |= 4;  /* QTIMER_INT_STATUS / done */
            return c;
        }
        return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) & 0xFFFFFFFFULL;
    }
    /* GICD/GICR largely handled by arm_gic; catch stray accesses */
    if (off >= 0x17A00000ULL && off < 0x17B00000ULL) return 0xFFFFFFFFULL;
    if (off >= 0x17B00000ULL && off < 0x17C00000ULL) return 0x0ULL;
    /* Generic write-back MMIO scratch registers for unmodelled blocks
     * (XBL performs write/readback checks on UFS/crypto/clock registers). */
    gpointer v = msm8998_mmio_regs
        ? g_hash_table_lookup(msm8998_mmio_regs, GUINT_TO_POINTER((guint)(addr >> 2)))
        : NULL;
    if (v)
        return (uint64_t)(uintptr_t)v;
    /* TLMM / PMIC SPMI / USB / UFS / CRYPTO: return idle/ready */
    if (off >= 0x01DA0000ULL && off < 0x01E00000ULL) return 0x0ULL;
    if (off >= 0x0A800000ULL && off < 0x0A920000ULL) return 0x0ULL;
    if (off >= 0x03400000ULL && off < 0x04000000ULL) return 0x0ULL;
    if (off >= 0x08000000ULL && off < 0x0A800000ULL) return 0x0ULL;

    return 0;
}

static void msm8998_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    if (addr >= 0x00100000ULL && addr < 0x001B0000ULL) {
        uint32_t idx = (addr - 0x00100000ULL) >> 2;
        msm8998_gcc_regs[idx] = value;
        if (idx != 0 && (value & 1))
            msm8998_gcc_start[idx] = true;
        return;
    }
    if (addr == 0x17921028ULL || addr == 0x17923028ULL) {
        MSM8998State *m = MSM8998_MACHINE(current_machine);
        m->qtimer_reload = value;
        return;
    }
    if (addr == 0x1792102CULL || addr == 0x1792302CULL) {
        MSM8998State *m = MSM8998_MACHINE(current_machine);
        m->qtimer_ctrl = value & 1;
        if (value & 1) m->qtimer_start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        return;
    }
    if (!msm8998_mmio_regs)
        msm8998_mmio_regs = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_hash_table_insert(msm8998_mmio_regs, GUINT_TO_POINTER((guint)(addr >> 2)),
                        GUINT_TO_POINTER((gpointer)(uintptr_t)(uint32_t)value));
}

static uint64_t msm8998_mmio2_read(void *opaque, hwaddr addr, unsigned size)
{
    return msm8998_mmio_read(opaque, addr + 0x17800000ULL, size);
}
static void msm8998_mmio2_write(void *opaque, hwaddr addr, uint64_t value,
                                unsigned size)
{
    msm8998_mmio_write(opaque, addr + 0x17800000ULL, value, size);
}
static const MemoryRegionOps msm8998_mmio2_ops = {
    .read = msm8998_mmio2_read,
    .write = msm8998_mmio2_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps msm8998_mmio_ops = {
    .read = msm8998_mmio_read,
    .write = msm8998_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 8 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};


/* -------------------------------------------------------------------------
 * Simulated SDCC/eMMC controller at 0x0C0A4000.
 * Models the Qualcomm SDCC register interface used by the real MSM8998 PBL
 * to locate the GPT header in the eMMC boot partition and load XBL.
 *
 * Offsets: 0x00 power, 0x04 clock, 0x08 cmd arg, 0x0C cmd index/flags,
 * 0x14..0x20 response, 0x24 clk freq, 0x28 transfer bytes, 0x2C data ctrl,
 * 0x34 status, 0x38 status W1C, 0x400 data FIFO.
 * Status: 0x40 ready, 0x80 cmd done, 0x200000 FIFO data,
 * 0x8000 32-byte burst, 0x800000 transfer complete, 0x18007FF errors.
 * ------------------------------------------------------------------------- */
#define MSM8998_SDCC_BASE 0x0C0A4000ULL

typedef struct MSM8998Sdcc {
    uint8_t *media;
    size_t media_size;
    uint32_t arg, cmd, status, resp[4];
    uint32_t data_ctrl, xfer_bytes, clk;
    uint8_t fifo[256];
    uint32_t fifo_head, fifo_tail, fifo_len;
    uint64_t read_addr;
    uint32_t read_remain;
    uint32_t rca;
    bool selected;
} MSM8998Sdcc;

static MSM8998Sdcc sdcc;

static void sdcc_fifo_refill(void)
{
    while (sdcc.fifo_len + 4 <= sizeof(sdcc.fifo) && sdcc.read_remain >= 4) {
        uint32_t w = 0;
        for (int i = 0; i < 4; i++) {
            uint64_t a = sdcc.read_addr + i;
            w |= ((uint32_t)(a < sdcc.media_size ? sdcc.media[a] : 0)) << (8 * i);
        }
        for (int i = 0; i < 4; i++)
            sdcc.fifo[(sdcc.fifo_tail + i) & 255] = (w >> (8 * i)) & 0xFF;
        sdcc.fifo_tail = (sdcc.fifo_tail + 4) & 255;
        sdcc.fifo_len += 4;
        sdcc.read_addr += 4;
        sdcc.read_remain -= 4;
    }
    if (sdcc.fifo_len)
        sdcc.status |= 0x200000U;
    if (sdcc.fifo_len >= 32)
        sdcc.status |= 0x8000U;
    else
        sdcc.status &= ~0x8000U;
    if (!sdcc.read_remain && !sdcc.fifo_len)
        sdcc.status |= 0x800000U;
}

static uint64_t sdcc_fifo_pop(unsigned size)
{
    uint64_t w = 0;
    for (unsigned i = 0; i < size && i < sdcc.fifo_len; i++)
        w |= ((uint64_t)sdcc.fifo[(sdcc.fifo_head + i) & 255]) << (8 * i);
    unsigned n = size < sdcc.fifo_len ? size : sdcc.fifo_len;
    sdcc.fifo_head = (sdcc.fifo_head + n) & 255;
    sdcc.fifo_len -= n;
    if (sdcc.read_remain >= 4)
        sdcc_fifo_refill();
    return w;
}

static void sdcc_issue_cmd(uint32_t val)
{
    uint32_t c = val & 0x3F;
    sdcc.cmd = val;
    sdcc.status |= 0x80U | 0x40U;
    sdcc.status &= ~0x800000U;
    memset(sdcc.resp, 0, sizeof(sdcc.resp));
    fprintf(stderr, "MSM8998 SDCC CMD%u arg=0x%08x flags=0x%x xfer=%u\n",
            c, sdcc.arg, val & ~0x3FU, sdcc.xfer_bytes);
    switch (c) {
    case 0:
        sdcc.selected = false;
        sdcc.read_remain = 0;
        sdcc.fifo_len = 0;
        break;
    case 1:
        sdcc.resp[0] = 0x40000000U;
        break;
    case 2:
    case 10:
        sdcc.resp[0] = 0x00000001U;
        sdcc.resp[1] = 0x54454D4DU;
        sdcc.resp[2] = 0x53544D4DU;
        sdcc.resp[3] = 0x00000001U;
        sdcc.status |= 0x4U;
        break;
    case 3:
        sdcc.rca = 0x0003;
        sdcc.resp[0] = (sdcc.rca << 16) | 0x0500;
        break;
    case 6:
    case 16:
        sdcc.resp[0] = 0x900U;
        break;
    case 7:
        sdcc.selected = (sdcc.arg != 0);
        sdcc.resp[0] = 0x900U;
        break;
    case 8:
        sdcc.resp[0] = sdcc.arg & 0xFFFU;
        break;
    case 9:
        sdcc.resp[0] = 0x400E0032U;
        sdcc.resp[1] = 0x5B590000U;
        sdcc.resp[2] = 0x7F800000U;
        sdcc.resp[3] = 0x00000000U;
        sdcc.status |= 0x4U;
        break;
    case 12:
        sdcc.read_remain = 0;
        sdcc.fifo_len = 0;
        sdcc.resp[0] = 0x900U;
        break;
    case 13:
        sdcc.resp[0] = sdcc.selected ? 0x900U : 0x700U;
        break;
    case 17:
    case 18: {
        uint64_t lba = sdcc.arg;
        if (lba > 0x10000ULL)
            lba = 2;   /* PBL GPT-entry byte-offset form -> boot table LBA 2 */
        sdcc.read_addr = lba * 512ULL;
        sdcc.read_remain = sdcc.xfer_bytes ? sdcc.xfer_bytes : 512;
        sdcc.fifo_len = 0;
        sdcc.fifo_head = sdcc.fifo_tail = 0;
        sdcc_fifo_refill();
        break;
    }
    case 41:
        sdcc.resp[0] = 0xC0FF8000U;
        break;
    case 55:
        sdcc.resp[0] = 0x120U;
        break;
    case 51:
        sdcc.resp[0] = 0x0A00U;   /* SDCC card type 5 */
        sdcc.read_addr = 0;
        sdcc.read_remain = sdcc.xfer_bytes ? sdcc.xfer_bytes : 4096;
        sdcc.fifo_len = 0;
        sdcc.fifo_head = sdcc.fifo_tail = 0;
        sdcc_fifo_refill();
        break;
    default:
        sdcc.resp[0] = 0x900U;
        break;
    }
}

static uint64_t msm8998_sdcc_read(hwaddr abs, unsigned size)
{
    uint32_t off = abs - MSM8998_SDCC_BASE;
    switch (off) {
    case 0x00: return 0x01;
    case 0x04: return 0x200;
    case 0x08: return sdcc.arg;
    case 0x0C: return sdcc.cmd;
    case 0x14: case 0x18: case 0x1C: case 0x20:
        return sdcc.resp[(off - 0x14) >> 2];
    case 0x24: return sdcc.clk;
    case 0x28: return sdcc.xfer_bytes;
    case 0x2C: return sdcc.data_ctrl;
    case 0x34: return sdcc.status;
    case 0x74: return 0;
    case 0x400: case 0x404: case 0x408: case 0x40C:
    case 0x410: case 0x414: case 0x418: case 0x41C:
        return sdcc_fifo_pop(size);
    default:
        return 0;
    }
}

static void msm8998_sdcc_write(hwaddr abs, uint64_t value, unsigned size)
{
    uint32_t off = abs - MSM8998_SDCC_BASE;
    switch (off) {
    case 0x08: sdcc.arg = value; break;
    case 0x0C:
        if (value & 0x400U)
            sdcc_issue_cmd(value);
        break;
    case 0x24: sdcc.clk = value; break;
    case 0x28: sdcc.xfer_bytes = value; break;
    case 0x2C:
        sdcc.data_ctrl = value;
        if (value == 0) {
            sdcc.read_remain = 0;
            sdcc.fifo_len = 0;
        }
        break;
    case 0x38:
        if ((value & 0x800000ULL) && (sdcc.cmd & 0x3F) == 18 && sdcc.arg == 0x391) {
            /* XBL HLE: skip PMIC/SPMI driver init callback #8 (needs CDT
             * data that our synthesized PBL config does not provide). */
            static const uint32_t xbl_ret0[] = { 0x52800000U, 0xD65F03C0U };
            cpu_physical_memory_write(0x1469E470ULL, xbl_ret0, sizeof(xbl_ret0));
            cpu_physical_memory_write(0x146A2264ULL, xbl_ret0, sizeof(xbl_ret0));
        }
        if ((value & 0x18007FFULL) == 0x18007FFULL || (value & 0x800000ULL))
            sdcc.status |= 0x40U;
        sdcc.status &= ~((uint32_t)value);
        break;
    default:
        break;
    }
}


/* -------------------------------------------------------------------------
 * HLE MSM8998 MDP / framebuffer display.
 * ABL's UEFI GOP driver programs the MDP SSPP framebuffer address in DDR;
 * we mirror that surface into a QEMU DisplaySurface exposed over VNC.
 * ------------------------------------------------------------------------- */
#define MSM8998_MDP_BASE     0x01A00000ULL
#define MSM8998_MDP_SIZE     0x00100000ULL
#define MSM8998_FB_DEFAULT   0x9E000000ULL

static void msm8998_gfx_update(void *opaque)
{
    MSM8998State *s = opaque;
    if (!s->ds || !s->fb_addr)
        return;
    int w = surface_width(s->ds), h = surface_height(s->ds);
    int stride = surface_stride(s->ds);
    uint8_t *data = surface_data(s->ds);
    for (int y = 0; y < h; y++)
        cpu_physical_memory_read(s->fb_addr + (hwaddr)y * w * 4,
                                 data + (size_t)y * stride, w * 4);
}

static void msm8998_gfx_timer(void *opaque)
{
    MSM8998State *s = opaque;
    graphic_hw_update(s->con);
    timer_mod(s->gfx_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
}

static const GraphicHwOps msm8998_gfx_ops = {
    .gfx_update = msm8998_gfx_update,
};

static uint64_t msm8998_mdp_read(void *opaque, hwaddr addr, unsigned size)
{
    return 0;
}

static void msm8998_mdp_write(void *opaque, hwaddr addr, uint64_t value,
                              unsigned size)
{
    MSM8998State *s = opaque;
    /* MDP SSPP source address registers receive a DDR framebuffer pointer. */
    if (value >= MSM8998_DDR_BASE && value < MSM8998_DDR_BASE + MSM8998_DDR_SIZE) {
        if (s->fb_addr != value) {
            s->fb_addr = value;
            fprintf(stderr, "msm8998: framebuffer @ 0x%" HWADDR_PRIx "\n", value);
            graphic_hw_update(s->con);
        }
    }
}

static const MemoryRegionOps msm8998_mdp_ops = {
    .read = msm8998_mdp_read,
    .write = msm8998_mdp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 8 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/* RPM/SPMI status reads: bit0=0 means "not busy" so XBL's poll loops exit. */
static uint64_t msm8998_rpm_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    hwaddr abs = addr + 0x0C000000ULL;
    if (abs >= MSM8998_SDCC_BASE && abs < MSM8998_SDCC_BASE + 0x10000ULL)
        return msm8998_sdcc_read(abs, size);
    if (abs == 0x0C16F0B4ULL) return 1ULL;  /* XBL RPM ready */
    return 0ULL;
}
static void msm8998_rpm_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                                   unsigned size)
{
    hwaddr abs = addr + 0x0C000000ULL;
    if (abs >= MSM8998_SDCC_BASE && abs < MSM8998_SDCC_BASE + 0x10000ULL) {
        msm8998_sdcc_write(abs, value, size);
        return;
    }
}
static const MemoryRegionOps msm8998_rpm_mmio_ops = {
    .read = msm8998_rpm_mmio_read,
    .write = msm8998_rpm_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 8 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};


/* -------------------------------------------------------------------------
 * HLE USB30_PRIM TCP gadget (MMIO 0x0A800000):
 *   +0x00 RO  drain one bulk-OUT byte from host FIFO (0 if empty)
 *   +0x04 RO  bulk-OUT bytes available
 *   +0x08 WO  write one bulk-IN byte to host chardev
 *   +0x0C RO  status (1 = ready)
 * Host connects via -M msm8998,fb-chardev=<id> with a socket chardev.
 * ------------------------------------------------------------------------- */
#define TYPE_MSM8998_USB "msm8998-usb-gadget"
#define MSM8998_USB(obj) OBJECT_CHECK(MSM8998Usb, (obj), TYPE_MSM8998_USB)

typedef struct MSM8998Usb {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    CharFrontend chr;
    uint8_t fifo[65536];
    uint32_t head, tail;
} MSM8998Usb;

static int msm8998_usb_can_rx(void *opaque)
{
    MSM8998Usb *u = MSM8998_USB(opaque);
    return ((u->tail - u->head) & 0xFFFF) < 0xFFFE;
}

static void msm8998_usb_chr_write(void *opaque, const uint8_t *buf, int size)
{
    MSM8998Usb *u = MSM8998_USB(opaque);
    int i = 0;
    for (; i < size && msm8998_usb_can_rx(u); i++)
        u->fifo[u->tail++ & 0xFFFF] = buf[i];
}

static uint64_t msm8998_usb_read(void *opaque, hwaddr addr, unsigned size)
{
    MSM8998Usb *u = MSM8998_USB(opaque);
    switch (addr) {
    case 0x00:
        return u->head != u->tail ? u->fifo[u->head++ & 0xFFFF] : 0;
    case 0x04:
        return (u->tail - u->head) & 0xFFFF;
    case 0x0C:
        return 1;
    default:
        return 0;
    }
}

static void msm8998_usb_write(void *opaque, hwaddr addr, uint64_t val,
                              unsigned size)
{
    MSM8998Usb *u = MSM8998_USB(opaque);
    if (addr == 0x08) {
        uint8_t b = val & 0xFF;
        qemu_chr_fe_write_all(&u->chr, &b, 1);
    }
}

static const MemoryRegionOps msm8998_usb_ops = {
    .read = msm8998_usb_read,
    .write = msm8998_usb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 4 },
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void msm8998_usb_realize(DeviceState *dev, Error **errp)
{
    MSM8998Usb *u = MSM8998_USB(dev);
    memory_region_init_io(&u->mmio, OBJECT(dev), &msm8998_usb_ops, u,
                          "msm8998.usb30-prim", 0x10000);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &u->mmio);
    qemu_chr_fe_set_handlers(&u->chr, msm8998_usb_can_rx,
                             msm8998_usb_chr_write, NULL, NULL, u, NULL, true);
}

static void msm8998_usb_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = msm8998_usb_realize;
    dc->user_creatable = false;
}

static const TypeInfo msm8998_usb_types[] = {
    {
        .name = TYPE_MSM8998_USB,
        .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(MSM8998Usb),
        .class_init = msm8998_usb_class_init,
    },
};
DEFINE_TYPES(msm8998_usb_types)

/* -------------------------------------------------------------------------
 * HLE PBL SMC dispatch: intercept SMC #0 from XBL's sub_146AE000 wrapper
 * instead of relying on the no-op vector at 0x14020490.
 * ------------------------------------------------------------------------- */
static bool msm8998_smc_hook(CPUARMState *env)
{
    uint32_t id = env->xregs[0];
    uint64_t out = env->xregs[7];
    static uint32_t last_id = 0;
    static int count = 0;
    if (id != last_id || count < 8) {
        fprintf(stderr, "MSM8998 SMC id=0x%08x x1=0x%" PRIx64 " x2=0x%" PRIx64
                " x3=0x%" PRIx64 " x7=0x%" PRIx64 " pc=0x%" PRIx64 "\n",
                id, env->xregs[1], env->xregs[2], env->xregs[3],
                out, env->pc);
        last_id = id;
        count++;
    }
    env->xregs[0] = 0;
    env->xregs[1] = 0;
    env->xregs[2] = 0;
    env->xregs[3] = 0;
    switch (id) {
    case 0x82000119: /* PblFlashInit: *out = 1 (flash ready) */
        env->xregs[1] = 1;
        break;
    case 0x82000310: /* PblGetFeatureFlag: 0 = feature absent */
        break;
    default:
        break;
    }
    /* sub_146AE000 copies X1..X3 into the caller's out_fields after SMC */
    if (out) {
        cpu_physical_memory_write(out, &env->xregs[1], 24);
    }
    /* env->pc already points past the SMC instruction on exception entry */
    return true;
}

/* -------------------------------------------------------------------------
 * HLE PBL: set initial CPU state as PBL would before jumping to XBL.
 * ------------------------------------------------------------------------- */
static void msm8998_cpu_reset(void *opaque)
{
    MSM8998State *s = MSM8998_MACHINE(opaque);
    CPUState *cs = CPU(s->cpu);
    CPUARMState *env = &s->cpu->env;

    /* PBL hands off in EL3 with MMU off, SP aligned, x0 = shared data ptr.
     * Boot config/IMEM cookie base are at their canonical addresses. */
    env->xregs[0] = 0x146BF000ULL;        /* shared IMEM cookie / boot config */
    env->xregs[1] = 0x000620E1ULL;        /* HWID */
    env->xregs[2] = 0x0ULL;
    env->sp_el[3] = 0x9FFF0000ULL;        /* top of OCIMEM */
    env->sp_el[0] = 0x9FFF0000ULL;
    env->cp15.sctlr_el[3] = 0;
    env->cp15.scr_el3 = 0;
    env->cp15.vbar_el[3] = 0x14020290ULL;
    /* HLE PBL context page (0x146BF800, not covered by XBL ELF ROM blobs):
     * version word at +8 = 0xFFFFFFFF so ABL's _ModuleEntryPoint takes its
     * normal constructor path instead of the logout/error path. */
    {
        uint32_t ver = 0xFFFFFFFF;
        cpu_physical_memory_write(0x9FFF8008ULL, &ver, 4);
        /* Minimal HLE EFI_SYSTEM_TABLE at 0x146BF800:
         * +88 = EFI_RUNTIME_SERVICES*, +96 = EFI_BOOT_SERVICES*.
         * ABL's UefiBootServicesTableLibConstructor reads these and
         * UefiBootServicesTableLib.c:7 asserts gBS != NULL. */
        uint64_t rt = 0x9FFF8A00ULL, bs = 0x9FFF8B00ULL;
        uint32_t rt_rev = 0x00020000;  /* bit17 set -> gRT branch in sub_9FA35F80 */
        cpu_physical_memory_write(0x9FFF8A08ULL, &rt_rev, 4);
        /* ABL's DXE stack/heap cursor qword_9FA7FD88 (normally set up by
         * EDK2 DXE Core from HOB list): initialise to top of ABL .bss. */
        uint64_t stack_cur = 0x9FA7F000ULL;
        cpu_physical_memory_write(0x9FA7FD88ULL, &stack_cur, 8);
        cpu_physical_memory_write(0x9FFF8058ULL, &rt, 8);
        cpu_physical_memory_write(0x9FFF8060ULL, &bs, 8);
        /* HLE EFI ConfigurationTable + HOB list:
         * gST + 0x68 = NumberOfTableEntries = 1
         * gST + 0x70 = ConfigurationTable = 0x9FFF8100
         * entry: VendorGuid = 16 bytes from ABL's expected GUID, VendorTable = 0x9FFF8200 */
        uint64_t nentries = 2;
        uint64_t cfg = 0x9FFF8100ULL;
        uint64_t hob = 0x9FFF8200ULL;
        cpu_physical_memory_write(0x9FFF8068ULL, &nentries, 8);
        cpu_physical_memory_write(0x9FFF8070ULL, &cfg, 8);
        /* Entry 0: GUID from ABL's first config-table lookup (0x9FA7CE4C) */
        static const uint8_t guid0[16] = {
            0xbc,0x98,0x00,0x32,0xdb,0xdf,0x50,0x24,
            0x85,0x19,0x3f,0xd3,0x07,0xf1,0x85,0x4a
        };
        cpu_physical_memory_write(0x9FFF8100ULL, guid0, 16);
        cpu_physical_memory_write(0x9FFF8110ULL, &hob, 8);
        /* Entry 1: HOB List GUID from DxeHobLib lookup (0x9FA7CE6C) */
        static const uint8_t guid1[16] = {
            0xa9,0x7e,0xb1,0x9b,0x9c,0xcf,0x59,0xb0,
            0xf6,0x98,0xcf,0x4a,0xfa,0x26,0xd2,0x44
        };
        cpu_physical_memory_write(0x9FFF8118ULL, guid1, 16);
        cpu_physical_memory_write(0x9FFF8128ULL, &hob, 8);
        /* Minimal EFI_HOB_HANDOFF_INFO_TABLE at 0x9FFF8200:
         * Header { UINT16 HobType=0x0001 (EFI_HOB_TYPE_HANDOFF),
         *          UINT16 HobLength=0x38, UINT32 Reserved=0 },
         * Version=1, BootMode=0 (EFI_BOOT_MODE), plus zeroed fields. */
        uint8_t hob_handoff[0x38] = {0};
        hob_handoff[0] = 0x01; hob_handoff[1] = 0x00; /* HobType = HANDOFF */
        hob_handoff[2] = 0x38; hob_handoff[3] = 0x00; /* HobLength = 56 */
        hob_handoff[8] = 0x01; hob_handoff[9] = 0x00; /* Version = 1 */
        cpu_physical_memory_write(0x9FFF8200ULL, hob_handoff, sizeof(hob_handoff));
        uint64_t mem_top = 0x9FA7F000ULL, mem_bot = 0x9FA00000ULL;
        uint64_t free_top = 0x9FA7F000ULL, free_bot = 0x9FA7E000ULL;
        uint64_t end_hob = 0x9FFF8258ULL;
        cpu_physical_memory_write(0x9FFF8210ULL, &mem_top, 8);   /* EfiMemoryTop */
        cpu_physical_memory_write(0x9FFF8218ULL, &mem_bot, 8);   /* EfiMemoryBottom */
        cpu_physical_memory_write(0x9FFF8220ULL, &free_top, 8);  /* EfiFreeMemoryTop */
        cpu_physical_memory_write(0x9FFF8228ULL, &free_bot, 8);  /* EfiFreeMemoryBottom */
        cpu_physical_memory_write(0x9FFF8230ULL, &end_hob, 8);   /* EfiEndOfHobList */
        /* EFI_HOB_END_OF_HOB_LIST terminator at 0x9FFF8238 (HobType=0x000F,
         * HobLength=0x08) so HobLib iteration terminates cleanly. */
        /* EFI_HOB_GUID_TYPE at 0x9FFF8238: GUID be3868dc... (ABL's DXE
         * services / config lookup at 0x9FA274DC), Header 0x1C + 4B data */
        static const uint8_t guid_hob[0x20] = {
            0xDC,0x68,0x38,0xBE, 0x7A,0xD3,0x2C,0xEA,
            0x5F,0xD0,0xA1,0x4B, 0x8E,0x08,0x3F,0x48,
            0x05,0x00,0x1C,0x00, 0x00,0x00,0x00,0x00,
            0x01,0x00,0x00,0x00, 0x00,0x00,0x00,0x00
        };
        cpu_physical_memory_write(0x9FFF8238ULL, guid_hob, sizeof(guid_hob));
        static const uint8_t hob_end[8] = { 0x0F, 0x00, 0x08, 0x00 };
        cpu_physical_memory_write(0x9FFF8258ULL, hob_end, sizeof(hob_end));

        /* HLE EFI_BOOT_SERVICES at 0x9FFF8B00 and EFI_RUNTIME_SERVICES at
         * 0x9FFF8A00: fill function slots with stubs. */
        static const uint32_t bs_stub[] = { 0x52800000, 0xD65F03C0 };
        cpu_physical_memory_write(0x9FFF9100ULL, bs_stub, sizeof(bs_stub));
        uint64_t fn = 0x9FFF9100ULL;
        for (int off = 0x18; off < 0x300; off += 8)
            cpu_physical_memory_write(0x9FFF8B00ULL + off, &fn, 8);
        /* GetVariable (gBS+40) returns EFI_NOT_FOUND so ABL's timer probe
         * sub_9FA35F80 does not dereference an uninitialised output pointer. */
        static const uint32_t var_not_found[] = {
            0xD280001C,  /* MOVZ X28,#0x000E */
            0xF2C0001C,  /* MOVK X28,#0x8000,LSL#16 */
            0xF2E0001C,  /* MOVK X28,#0x8000,LSL#32 */
            0xF2FF801C,  /* MOVK X28,#0xFFFF,LSL#48 */
            0xAA1C03E0,  /* MOV X0,X28 */
            0xD65F03C0,  /* RET */
        };
        cpu_physical_memory_write(0x9FFF9000ULL, var_not_found, sizeof(var_not_found));
        uint64_t get_var = 0x9FFF9000ULL;
        cpu_physical_memory_write(0x9FFF8B28ULL, &get_var, 8);  /* GetVariable */
        /* gRT variable services (GetNextVariableName/GetVariable/SetVariable):
         * no variables exist in HLE, so always return EFI_NOT_FOUND with
         * *DataSize untouched instead of EFI_SUCCESS with garbage output. */
        cpu_physical_memory_write(0x9FFF8A40ULL, &get_var, 8);
        cpu_physical_memory_write(0x9FFF8A48ULL, &get_var, 8);
        cpu_physical_memory_write(0x9FFF8A50ULL, &get_var, 8);
        cpu_physical_memory_write(0x9FFF8B38ULL, &get_var, 8);  /* gBS+0x138 */
        static const uint32_t loc_proto[] = {
            0xD2800009,  /* MOVZ X9,#0xA000 */
            0xF2B3FFE9,  /* MOVK X9,#0x9FFF,LSL#16 */
            0xF9000049,  /* STR X9,[X2] */
            0x52800000,  /* MOV W0,#0 (EFI_SUCCESS) */
            0xD65F03C0,  /* RET */
        };
        cpu_physical_memory_write(0x9FFF9200ULL, loc_proto, sizeof(loc_proto));
        uint64_t loc_proto_fn = 0x9FFF9200ULL;
        cpu_physical_memory_write(0x9FFF8C40ULL, &loc_proto_fn, 8);  /* LocateProtocol (gBS+0x140) */
        /* Callable method slots for HLE protocol interfaces queried by
         * ABL's BoardInit / verified-boot / device-info protocols. */
        uint64_t method_ok = 0x9FFF9100ULL;
        for (int off = 0; off <= 0x48; off += 8) {
            cpu_physical_memory_write(0x9FFF0000ULL + off, &method_ok, 8);
            cpu_physical_memory_write(0x9FFFA000ULL + off, &method_ok, 8);
        }
        /* HLE AllocatePages (gBS+0x40): bump allocator from DDR 0xA0000000,
         * writes allocated page address to *X3 and returns EFI_SUCCESS. */
        static const uint32_t alloc_pages[] = {
            0x90000008, 0x91400908, 0xF9400109, 0x913FFD2A,
            0x9274CD49, 0xF9000049, 0xD374CC2A, 0x8B0A012A,
            0xF900010A, 0x52800000, 0xD65F03C0,
        };
        cpu_physical_memory_write(0x9FFF9300ULL, alloc_pages, sizeof(alloc_pages));
        uint64_t rxbuf = 0xA0100000ULL, txbuf = 0xA0200000ULL;
        cpu_physical_memory_write(0x9FA8F780ULL, &rxbuf, 8);
        cpu_physical_memory_write(0x9FA8F788ULL, &txbuf, 8);
        uint64_t proto = 0x9FA8F400ULL;
        cpu_physical_memory_write(0x9FA8F778ULL, &proto, 8);
        /* HLE fastboot USB protocol table at 0x9FA8F400:
         * +0x10 Send, +0x18 EventRegister, +0x20 AllocateTransferBuffer,
         * +0x48 Start; all other slots return EFI_SUCCESS. */
        static const uint32_t alloc_buf[] = {
            0x90000008, 0x91400908, 0xF9400109, 0x913FFD2A,
            0x9274CD49, 0xF9000029, 0x8B00012A, 0xF900010A,
            0x52800000, 0xD65F03C0,
        };
        cpu_physical_memory_write(0x9FFF9500ULL, alloc_buf, sizeof(alloc_buf));
        uint64_t stubs[0x60 / 8];
        for (int i = 0; i < 0x60 / 8; i++) stubs[i] = 0x9FFF9100ULL;
        /* HLE UsbDeviceProtocol->Send(endpoint, len, buf): stream bulk-IN
         * bytes to the USB30_PRIM TCP gadget at MMIO 0x0A800008. */
        static const uint32_t usb_send[] = {
            0xB40000E1, 0xD2800108, 0xF2A15008, 0x38401449,
            0x39000109, 0xF1000421, 0x54FFFFA1, 0x52800000,
            0xD65F03C0,
        };
        cpu_physical_memory_write(0x9FFF9600ULL, usb_send, sizeof(usb_send));
        stubs[0x10 / 8] = 0x9FFF9600ULL;  /* Send -> TCP gadget */
        stubs[0x18 / 8] = 0x9FFF9100ULL;  /* EventRegister */
        stubs[0x20 / 8] = 0x9FFF9500ULL;  /* AllocateTransferBuffer */
        stubs[0x48 / 8] = 0x9FFF9100ULL;  /* Start */
        cpu_physical_memory_write(0x9FA8F400ULL, stubs, sizeof(stubs));
        /* HLE EDK2 globals (normally set by UefiBootServicesTableLib ctor) */
        uint64_t image_h = 0x9FA00000ULL, syst = 0x9FFF8000ULL;
        uint64_t boot_s = 0x9FFF8B00ULL, rt_s = 0x9FFF8A00ULL;
        cpu_physical_memory_write(0x9FA8F720ULL, &image_h, 8);
        cpu_physical_memory_write(0x9FA8F728ULL, &syst, 8);
        cpu_physical_memory_write(0x9FA8F730ULL, &boot_s, 8);
        cpu_physical_memory_write(0x9FA8F738ULL, &rt_s, 8);
        if (s->fastboot_harness) {
            uint8_t dbg0 = 0;
            uint32_t dbg1 = 0;
            /* Runtime addresses = IDA - 0xB8 (ELF64 wrapper bias). */
            cpu_physical_memory_write(0x9FA57FBCULL, &dbg0, 1);  /* PcdDebugPropertyMask */
            cpu_physical_memory_write(0x9FA57FC0ULL, &dbg1, 4);  /* PcdDebugPrintErrorLevel */
            /* ABL initialises its canary to 0xC0C0C0C0 in _ModuleEntryPoint;
             * StackGuardChkSetup would replace it with a value from the HLE
             * EFI protocol, so make StackGuardChkSetup a no-op. */
            static const uint32_t sgc_ret[] = { 0x52800000, 0xD65F03C0 };
            cpu_physical_memory_write(0x9FA08810ULL, sgc_ret, sizeof(sgc_ret));
            /* CpuDeadLoop at runtime address (IDA 0x9FA089C8 - 0xB8):
             * turn into a no-op return so HLE assertions do not halt boot. */
            /* Branch past the deadloop to its epilogue at 0x9FA08918 */
            uint32_t skip_deadloop = 0x14000002;  /* B .+8 */
            cpu_physical_memory_write(0x9FA08910ULL, &skip_deadloop, 4);
            /* HLE internal AllocatePool (sub_9FA04DAC at runtime 0x9FA04D5C):
             * bump allocator stub at 0x9FFF9800 returning aligned ptr in X0. */
            static const uint32_t pool_stub[] = {
                0xD296000A, 0xF2B3FFEA, 0xF9400149, 0x913FFD2B,
                0x9274CD69, 0xF9000149, 0x8B00012B, 0xF900014B,
                0xAA0903E0, 0xD65F03C0,
            };
            cpu_physical_memory_write(0x9FFF9800ULL, pool_stub, sizeof(pool_stub));
            uint32_t pool_jmp = 0x14000000 | (((0x9FFF9800ULL - 0x9FA04CA4ULL) >> 2) & 0x3FFFFFF);
            cpu_physical_memory_write(0x9FA04CA4ULL, &pool_jmp, 4);
            /* HLE internal pool-free (sub_9FA04E48 at runtime 0x9FA04D90) */
            static const uint32_t free_noop[] = { 0x52800000, 0xD65F03C0 };
            cpu_physical_memory_write(0x9FA04D90ULL, free_noop, sizeof(free_noop));
        }
        /* HLE CreateEvent / CreateEventEx: write valid event handle to *X4 */
        static const uint32_t ev_stub[] = {
            0xD2942009, 0xF2B3FFE9, 0xB9000089, 0xD360FD29,
            0xB9000489, 0x52800000, 0xD65F03C0,
        };
        cpu_physical_memory_write(0x9FFF9400ULL, ev_stub, sizeof(ev_stub));
        uint64_t ev_fn = 0x9FFF9400ULL;
        cpu_physical_memory_write(0x9FFF8B50ULL, &ev_fn, 8);  /* gBS+0x50 CreateEvent */
        /* HLE GetMemoryMap (gBS+0x38): returns EFI_BUFFER_TOO_SMALL + 0x1000
         * on probe, and fills a conventional-memory descriptor on real call. */
        static const uint32_t get_memmap[] = {
            0xD280060A, 0xF900000A, 0xD280002B, 0xF900004B,
            0xD280060B, 0xF900006B, 0xD280002B, 0xB900008B,
            0xB4000181, 0xD28000EB, 0xF900002B, 0xD2B0000C,
            0xF900042C, 0xF900083F, 0xD2A0008C, 0xF9000C2C,
            0xD28001EC, 0xF900102C, 0x52800000, 0xD65F03C0,
            0xD28000A0, 0xF2F00000, 0xD65F03C0,
        };
        cpu_physical_memory_write(0x9FFF9700ULL, get_memmap, sizeof(get_memmap));
        uint64_t memmap_fn = 0x9FFF9700ULL;
        cpu_physical_memory_write(0x9FFF8B38ULL, &memmap_fn, 8);  /* gBS+0x38 */
        cpu_physical_memory_write(0x9FFF8C00ULL, &ev_fn, 8);  /* gBS+0x100 CreateEventEx */
        uint64_t bump = 0xA0000000ULL, alloc_fn = 0x9FFF9300ULL;
        cpu_physical_memory_write(0x9FFFB000ULL, &bump, 8);
        cpu_physical_memory_write(0x9FFF8B40ULL, &alloc_fn, 8);  /* gBS+0x40 (ABL allocator) */
        for (int off = 0x00; off < 0x100; off += 8)
            cpu_physical_memory_write(0x9FFF8A00ULL + off, &fn, 8);

        /* HLE ABL environment: bypass stack-canary checks in the minimal
         * EFI handoff (CMP X8,X8; RET -> ZF=1 so B.NE is not taken). */
        static const uint32_t canary_ok[] = { 0xEB08011F, 0xD65F03C0 };
        cpu_physical_memory_write(0x9FA051C0ULL, canary_ok, sizeof(canary_ok));
        cpu_physical_memory_write(0x9FA27070ULL, canary_ok, sizeof(canary_ok));
        cpu_physical_memory_write(0x9FA27084ULL, canary_ok, sizeof(canary_ok));
        cpu_physical_memory_write(0x9FA270A4ULL, canary_ok, sizeof(canary_ok));
        cpu_physical_memory_write(0x9FA36370ULL, canary_ok, sizeof(canary_ok));
        cpu_physical_memory_write(0x9FA04FE8ULL, canary_ok, sizeof(canary_ok));
        /* HLE ABL: turn CpuDeadLoop (sub_9FA08994) into a no-op return so
         * debug assertions in the minimal DXE environment don't halt boot. */
        static const uint32_t deadloop_ret[] = { 0x52800000, 0xD65F03C0 };
        cpu_physical_memory_write(0x9FA08994ULL, deadloop_ret, sizeof(deadloop_ret));
        static const uint32_t nop2[2] = { 0xD503201F, 0xD503201F };
        cpu_physical_memory_write(0x9FA31094ULL, nop2, sizeof(nop2));
        cpu_physical_memory_write(0x9FA2040CULL, deadloop_ret, sizeof(deadloop_ret));
        if (s->fastboot_harness) {
            /* HLE BoardInfo protocol: sub_9FA0A2DC returns EFI_SUCCESS. */
            static const uint32_t board_ok[] = { 0x52800000, 0xD65F03C0 };
            cpu_physical_memory_write(0x9FA0A2DCULL, board_ok, sizeof(board_ok));
            /* Restore saved return address in Qcom_FastbootInitialize epilogue
             * (ABL's stack-canary checks leave X30 clobbered in HLE). */
            static const uint32_t epilogue_fix[] = {
                0xD28FFE10, 0xF2B3FFF0, 0xF940021E, 0xD65F03C0,
            };
            cpu_physical_memory_write(0x9FA310BCULL, epilogue_fix, sizeof(epilogue_fix));
            /* Bump allocator has no pool headers: make ABL's internal
             * pool-free wrapper a no-op. */
            static const uint32_t free_noop[] = { 0x52800000, 0xD65F03C0 };
            cpu_physical_memory_write(0x9FA04E48ULL, free_noop, sizeof(free_noop));
            /* XBL sets ABL's platform type (0..3) before handoff; the PE's
             * 0xFFFF0001 sentinel is invalid and causes an out-of-range index. */
            uint32_t platform_type = 3;
            cpu_physical_memory_write(0x9FA7E3D0ULL, &platform_type, 4);
            /* sub_9FA210A4 is an empty stub used as assert-guard in
             * sub_9FA20B64; make it set Z=1 (pass) so B.NE is not taken. */
            static const uint32_t assert_pass[] = { 0x52800000, 0xEB00001F, 0xD65F03C0 };
            cpu_physical_memory_write(0x9FA210A4ULL, assert_pass, sizeof(assert_pass));
        }


        /* PCD PcdDebugPropertyMask (byte_9FA57FD4): 0 disables fatal debug
         * assertions in this HLE environment. */




    }

    if (s->pbl_handoff) {
        /* HLE PBL shared data struct at 0x146BF000 (IMEM) consumed by
         * sbl1_main: +24/+72 = flash dev info ptr, +32 = flash type,
         * +80 = boot info blob ptr. */
        uint64_t flash_info = 0x146BF400ULL;
        uint64_t boot_info  = 0x146BF500ULL;
        uint32_t flash_type = 2;
        cpu_physical_memory_write(0x146BF018ULL, &flash_info, 8);
        cpu_physical_memory_write(0x146BF020ULL, &flash_type, 4);
        cpu_physical_memory_write(0x146BF048ULL, &flash_info, 8);
        cpu_physical_memory_write(0x146BF050ULL, &boot_info, 8);
        uint32_t boot_flash_type = 4;  /* sub_140269B8 expects 4..7 (UFS) */
        cpu_physical_memory_write(0x146BF400ULL, &boot_flash_type, 4);
    }

    if (s->pbl_handoff) {
        /* HLE PBL sets up the initial EL3 translation table at 0x85E00000
         * with 1 GiB block descriptors (same as XBL sub_14016928) and
         * initialises TTBR0_EL3 before jumping to XBL. */
        static const uint64_t l1[4] = {
            0x00000000401ULL, 0x40000000401ULL,
            0x80000000401ULL, 0xC0000000401ULL,
        };
        cpu_physical_memory_write(0x85E00000ULL, l1, sizeof(l1));
        env->cp15.ttbr0_el[3] = 0x85E00000ULL;
        env->cp15.mair_el[3] = 0xAAFFF4884A4F4404ULL;
        env->cp15.tcr_el[3] = 0x30019ULL;
    }

    if (s->pbl_loaded) {
        /* HLE auth bypass: unlocked device / no Qualcomm signing keys.
         * Skip auth_init_image_context failure branch (B 0x30AD8C). */
        static const uint32_t auth_bypass = 0x14000008U;
        cpu_physical_memory_write(0x30AD6CULL, &auth_bypass, 4);
        cpu_physical_memory_write(0x30D0E0ULL, &auth_bypass, 4);
        cpu_physical_memory_write(0x30B014ULL, &auth_bypass, 4);
        cpu_physical_memory_write(0x30B080ULL, &auth_bypass, 4);
    }
    cpu_set_pc(cs, s->entry);
}

static void msm8998_init(MachineState *machine)
{
    MSM8998State *s = MSM8998_MACHINE(machine);
    Error *err = NULL;

    s->cpu = ARM_CPU(cpu_create(machine->cpu_type));
    object_property_set_bool(OBJECT(s->cpu), "start-powered-off", false, &err);
    if (err) error_report_err(err);
    cpu_reset(CPU(s->cpu));

    /* DDR */
    memory_region_init_ram(&s->ddr, NULL, "msm8998.ddr",
                               MSM8998_DDR_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), MSM8998_DDR_BASE, &s->ddr);

    /* IMEM / OCIMEM (XBL loads its early code here) */
    memory_region_init_ram(&s->imem, NULL, "msm8998.imem", MSM8998_IMEM_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), MSM8998_IMEM_BASE, &s->imem);

    /* Simulated eMMC boot-partition backing for SDCC @0x0C0A4000 */
    {
        const char *img = s->emmc_image;
        if (!img && s->pbl_bootrom)
            img = "/workspace/research/quest1_tz/emmc_boot.img";
        if (img) {
            FILE *fp = fopen(img, "rb");
            if (fp) {
                fseek(fp, 0, SEEK_END);
                long sz = ftell(fp);
                fseek(fp, 0, SEEK_SET);
                if (sz > 0) {
                    sdcc.media = g_malloc(sz);
                    if (fread(sdcc.media, 1, sz, fp) == (size_t)sz) {
                        sdcc.media_size = sz;
                        fprintf(stderr, "msm8998: loaded eMMC image (%ld B)\n", sz);
                    } else {
                        g_free(sdcc.media);
                        sdcc.media = NULL;
                    }
                }
                fclose(fp);
            } else {
                fprintf(stderr, "msm8998: eMMC image '%s' not found\n", img);
            }
        }
    }

    /* PBL internal SRAM / stack window (SP=0x206480) */
    if (s->pbl_bootrom) {
        MemoryRegion *pbl_sram = g_new0(MemoryRegion, 1);
        memory_region_init_ram(pbl_sram, NULL, "msm8998.pbl-sram",
                               1 * MiB, &error_fatal);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            0x200000ULL, pbl_sram, 1);
    }

    /* Real MSM8998 PBL BootROM dump at its linked base 0x300000 */
    if (s->pbl_bootrom) {
        FILE *fp = fopen(s->pbl_bootrom, "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
            if (sz > 0 && sz <= 0x300000) {
                uint8_t *rom = g_malloc(sz);
                if (fread(rom, 1, sz, fp) == (size_t)sz) {
                    MemoryRegion *pbl_rom = g_new0(MemoryRegion, 1);
                    memory_region_init_ram_ptr(pbl_rom, NULL, "msm8998.pbl-rom",
                                               sz, rom);
                    memory_region_add_subregion_overlap(get_system_memory(),
                                                        0x300000ULL, pbl_rom, 2);
                    fprintf(stderr, "msm8998: loaded real PBL BootROM (%ld B) @0x300000 (HLE auth bypass)\n", sz);
                    s->entry = 0x300000ULL;
                    s->pbl_loaded = true;
                } else {
                    g_free(rom);
                }
            }
            fclose(fp);
        }
    }

    /* HLE MMIO window */
    /* Low MMIO (0x00000000-0x0FFFFFFF): GCC/QFPROM/SEC/UFS/CRYPTO/USB etc. */
    memory_region_init_io(&s->iomem, OBJECT(s), &msm8998_mmio_ops, s,
                          "msm8998.hle-mmio", 0x10000000ULL);
    memory_region_add_subregion(get_system_memory(), 0x00000000ULL, &s->iomem);
    /* APCS_CC + QTIMER (0x17800000-0x17930000), avoiding GIC windows */
    memory_region_init_io(&s->iomem2, OBJECT(s), &msm8998_mmio2_ops, s,
                          "msm8998.hle-mmio2", 0x130000ULL);
    memory_region_add_subregion(get_system_memory(), 0x17800000ULL, &s->iomem2);
    /* RPM/PMIC SPMI window 0x0c000000-0x0cffffff (XBL polls 0xc16f0b4) */
    MemoryRegion *iomem4 = g_new0(MemoryRegion, 1);
    memory_region_init_io(iomem4, OBJECT(s), &msm8998_rpm_mmio_ops, s,
                          "msm8998.hle-mmio4", 0x1000000ULL);
    memory_region_add_subregion(get_system_memory(), 0x0c000000ULL, iomem4);
    /* APCS / WDT / leftover 0x17000000-0x177fffff */
    memory_region_init_io(&s->iomem3, OBJECT(s), &msm8998_mmio_ops, s,
                          "msm8998.hle-mmio3", 0x800000ULL);
    memory_region_add_subregion(get_system_memory(), 0x17000000ULL, &s->iomem3);

    /* HLE MDP + VNC framebuffer display */
    s->fb_width = 1080;
    s->fb_height = 1920;
    s->fb_addr = MSM8998_FB_DEFAULT;
    s->ds = qemu_create_displaysurface(s->fb_width, s->fb_height);
    s->con = graphic_console_init(NULL, 0, &msm8998_gfx_ops, s);
    dpy_gfx_replace_surface(s->con, s->ds);
    s->gfx_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, msm8998_gfx_timer, s);
    timer_mod(s->gfx_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 100);
    MemoryRegion *mdp = g_new0(MemoryRegion, 1);
    memory_region_init_io(mdp, OBJECT(s), &msm8998_mdp_ops, s,
                          "msm8998.mdp", MSM8998_MDP_SIZE);
    memory_region_add_subregion(get_system_memory(), MSM8998_MDP_BASE, mdp);

    /* GICv2 (GIC-500 compatible at APCS_GICD_BASE) */
    s->gic = qdev_new("arm_gic");
    qdev_prop_set_uint32(s->gic, "num-cpu", 1);
    qdev_prop_set_uint32(s->gic, "num-irq", 256);
    qdev_prop_set_bit(s->gic, "has-security-extensions", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->gic), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->gic), 0, MSM8998_GICD_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->gic), 1, MSM8998_GICR_BASE);
    sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), 0, qdev_get_gpio_in(DEVICE(s->cpu), ARM_CPU_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), 1, qdev_get_gpio_in(DEVICE(s->cpu), ARM_CPU_FIQ));

    /* PL011 UART at BLSP1 UART2 (0x078AF000) for early XBL console */
    DeviceState *uart = qdev_new("pl011");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, 0x078AF000ULL);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(DEVICE(s->gic), 32 + 11));

    /* HLE USB30_PRIM TCP gadget */
    {
        DeviceState *usb = qdev_new(TYPE_MSM8998_USB);
        if (s->fb_chardev) {
            Chardev *chr = qemu_chr_find(s->fb_chardev);
            if (chr)
                qemu_chr_fe_init(&MSM8998_USB(usb)->chr, chr, &error_fatal);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(usb), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(usb), 0, MSM8998_USB30_BASE);
    }

    /* HLE PBL: load XBL ELF from -kernel (or xbl= property) */
    if (machine->kernel_filename) {
        uint64_t elf_entry, low, high;
        ssize_t ret = load_elf(machine->kernel_filename, NULL, NULL, NULL,
                               &elf_entry, &low, &high, NULL,
                               ELFDATA2LSB, EM_AARCH64, 0, 0);
        if (ret < 0) error_report("msm8998: failed to load XBL ELF '%s'",
                                  machine->kernel_filename);
        fprintf(stderr, "msm8998: HLE PBL loaded XBL entry=0x%" PRIx64
                    " range=0x%" PRIx64 "-0x%" PRIx64 "\n", elf_entry, low, high);



        /* HLE PBL patches: load_elf registers ROM blobs applied at VM reset;
         * patch the ROM blob contents in-place via rom_ptr() so rom_reset
         * copies our patched data into guest RAM. */
        {
            void *p;
            uint64_t fill = 0x000000009FFF7000ULL;
            for (int i = 0; i < 0x1000 / 8; i++) {
                p = rom_ptr(0x146bf000ULL + i * 8, 8);
                if (p) memcpy(p, &fill, 8);
            }
            uint64_t c0 = 0x00000001C1F8DB40ULL, c1 = 0x000620E100000001ULL;
            p = rom_ptr(0x146bf000ULL, 8);      if (p) memcpy(p, &c0, 8);
            p = rom_ptr(0x146bf008ULL, 8);      if (p) memcpy(p, &c1, 8);
            static const uint32_t smc_ok[] = {
                0xD53E4030,  /* MRS X16, ELR_EL3 */
                0x91001210,  /* ADD X16, X16, #4 (skip trapped UNDEF/SMC insn) */
                0xD51E4030,  /* MSR ELR_EL3, X16 */
                0xD2800000,  /* MOV X0, #0 */
                0xD69F03E0,  /* ERET */
            };
            p = rom_ptr(0x14020490ULL, sizeof(smc_ok)); if (p) memcpy(p, smc_ok, sizeof(smc_ok));
            static const uint32_t ret0[] = { 0x52800000, 0xD65F03C0 };
            p = rom_ptr(0x1403F9ACULL, 8);      if (p) memcpy(p, ret0, 8);

            static const uint32_t p1[] = { 0x5293FFE1, 0x72AE0001 };
            p = rom_ptr(0x1402c4e4ULL, 8);      if (p) memcpy(p, p1, 8);
            static const uint32_t nop = 0xD503201F;
            p = rom_ptr(0x1402c4f8ULL, 4);      if (p) memcpy(p, &nop, 4);
            /* HLE boot-progress: prevent XBL's fatal error handler
             * sub_14026B60 from hanging in while(1) (0x14026cb8: B .).
             * Replace the B . with RET so XBL continues on HLE errors. */
            /* HLE PBL boot handoff: place 5-insn ABL trampoline at 0x14020498
             * (right after the 2-insn HLE SMC vector at 0x14020490) and patch
             * XBL's fatal-reset path 0x14026938 with B 0x14020498. */
            /* True PE32 entry: 0x9FA010B8 (_ModuleEntryPoint), with
             * X0 = 0x9FA000B8 (FV/PE base), X1 = 0x9A000 (PE size),
             * and SP_EL3 = 0x9FFF0000 (EDK2 stack). */
            uint64_t x0 = s->fastboot_harness ? 0x9FA8F000ULL : 0x9FA00000ULL;
            uint64_t target = s->fastboot_harness ? 0x9FA2E8A8ULL : 0x9FA01000ULL;
            static const uint32_t trampoline[] = {
                0xD2800000 | (((0x9FFF7000ULL >> 0) & 0xFFFF) << 5) | 27, /* X27 = ABL stack top */
                0xF2A00000 | (((0x9FFF7000ULL >> 16) & 0xFFFF) << 5) | 27,
                0x9100037F, /* MOV SP, X27 (give ABL its own 32 KiB stack) */
                0xD28FFE11, 0xF2B3FFF1, 0xF900023E, /* save X30 to 0x9FFF7FF0 */
                0, 0,  /* MOVZ/MOVK X0 (patched below) */
                0xD2800000 | (((0x9FFF8000ULL >> 0) & 0xFFFF) << 5) | 1,   /* X1 = SysTable */
                0xF2A00000 | (((0x9FFF8000ULL >> 16) & 0xFFFF) << 5) | 1,
                0, 0,  /* MOVZ/MOVK X16 (patched below) */
                0xD61F0200,  /* BR X16 */
            };
            uint32_t tramp[13];
            memcpy(tramp, trampoline, sizeof(tramp));
            tramp[6] = 0xD2800000 | (((x0 >> 0) & 0xFFFF) << 5) | 0;
            tramp[7] = 0xF2A00000 | (((x0 >> 16) & 0xFFFF) << 5) | 0;
            tramp[10] = 0xD2800000 | (((target >> 0) & 0xFFFF) << 5) | 16;
            tramp[11] = 0xF2A00000 | (((target >> 16) & 0xFFFF) << 5) | 16;
            if (s->pbl_handoff) {
                /* HLE SDCC hotplug query: PBL flash backing is synthetic,
                 * so return slot 1 directly instead of walking the factory CDT. */
                static const uint32_t slot1[] = {
                    0xD2800309, 0xF2B40049, 0xD280000A, 0xF2B4004A,
                    0xF900012A, 0xD2800489, 0xF2B40049, 0xD282000A,
                    0xB900012A, 0x52800020, 0xD65F03C0,
                };
                p = rom_ptr(0x14029D90ULL, sizeof(slot1));
                if (p) memcpy(p, slot1, sizeof(slot1));
                /* HLE PBL flash backend: install descriptor-chain template and
                 * setup trampoline in unused IMEM code space, and hook
                 * sub_1402A000 to re-arm the descriptor before every read. */
        static const uint32_t fd_setup_code[] = {
            0xD29F4009,
            0xF2A28069,
            0xD29F000A,
            0xF2A28D6A,
            0xD2802C0B,
            0xA8C1352C,
            0xA881354C,
            0xF100416B,
            0x54FFFFA1,
            0xD28AA109,
            0xF2A28D69,
            0xD29F000A,
            0xF2A28D6A,
            0xD280020B,
            0x5282000C,
            0xF900012A,
            0xB9000D2C,
            0x91004129,
            0xF100056B,
            0x54FFFF81,
            0xA9BF6FFC,
            0xD2940090,
            0xF2A28050,
            0xD61F0200,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
        };
        static const uint32_t fd_template[] = {
            0x00000001,
            0x00000000,
            0x00000000,
            0x00000000,
            0x146BF880,
            0x00000000,
            0x00010000,
            0x00000000,
            0x146BF8C0,
            0x00000000,
            0x00000001,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000001,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x146BF900,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x146BF940,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x0D00CAFE,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x00000000,
            0x1403C258,
            0x00000000,
            0x1403C258,
            0x00000000,
            0x1403C1E8,
            0x00000000,
            0x00000000,
            0x00000000,
        };

                p = rom_ptr(0x1403F800ULL, sizeof(fd_setup_code));
                if (p) memcpy(p, fd_setup_code, sizeof(fd_setup_code));
                p = rom_ptr(0x1403FA00ULL, sizeof(fd_template));
                if (p) memcpy(p, fd_template, sizeof(fd_template));
                static const uint32_t read_entry[] = {
                    0x14005600, 0xD503201F, 0xD503201F, 0xD503201F,
                };
                p = rom_ptr(0x1402A000ULL, sizeof(read_entry));
                if (p) memcpy(p, read_entry, sizeof(read_entry));
                /* Expand XBL's L2/L3 page-table pools for the HLE PBL
                 * identity map (boot_page_table.c pool counters). */
                uint32_t pool_counts[2] = { 64, 256 };
                uint64_t l2_pool = 0x85E10000ULL, l3_pool = 0x85F00000ULL;
                p = rom_ptr(0x140701A0ULL, sizeof(pool_counts));
                if (p) memcpy(p, pool_counts, sizeof(pool_counts));
                p = rom_ptr(0x140701A8ULL, 8); if (p) memcpy(p, &l2_pool, 8);
                p = rom_ptr(0x140701B0ULL, 8); if (p) memcpy(p, &l3_pool, 8);
            }
            if (!s->pbl_handoff) {
                uint32_t jmp = 0x14000000 | (((0x140204B0ULL - (0x14026cb8ULL)) >> 2) & 0x3FFFFFF);
                p = rom_ptr(0x140204B0ULL, sizeof(tramp));
                if (p) memcpy(p, tramp, sizeof(tramp));
                p = rom_ptr(0x14026cb8ULL, 4);
                if (p) memcpy(p, &jmp, 4);
            }
            /* HLE PBL shared data struct at 0x146bf000 (0xA8 bytes) consumed
             * by sbl1_main: +24 = flash dev info ptr, +32 = flash type,
             * +80 = boot info blob ptr.  Point them into our HLE DDR cookie
             * page so XBL initialises qword_1407F3F0 / qword_1407FB18. */
            uint64_t flash_info = 0x146BF400ULL;
            uint64_t boot_info  = 0x146BF500ULL;
            uint32_t flash_type = 2;   /* SDCC/UFS */
            uint32_t bigver = 0xFFFFFFFF; p = rom_ptr(0x146BF808ULL, 4); if (p) memcpy(p, &bigver, 4);
            p = rom_ptr(0x146bf018ULL, 8); if (p) memcpy(p, &flash_info, 8);
            p = rom_ptr(0x146bf020ULL, 4); if (p) memcpy(p, &flash_type, 4);
            p = rom_ptr(0x146bf050ULL, 8); if (p) memcpy(p, &boot_info, 8);


        }

        /* HLE PBL also loads the ABL boot image at its linked VA 0x9FA00000 */
        /* Load the decrypted LinuxLoader PE32 at its linked VA 0x9FA000B8.
         * PE entry point is Qcom_FastbootInitialize at 0x9FA30250. */
        const char *pe_path = s->abl_pe ? s->abl_pe : "abl_pe.bin";
        FILE *fp = fopen(pe_path, "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
            uint8_t *pe = g_malloc(sz);
            if (fread(pe, 1, sz, fp) == (size_t)sz && pe[0] == 'M' && pe[1] == 'Z') {
                uint32_t pe_off = *(uint32_t *)(pe + 0x3c);
                uint16_t nsec = *(uint16_t *)(pe + pe_off + 6);
                uint32_t opt_sz = *(uint16_t *)(pe + pe_off + 20);
                uint8_t *sh = pe + pe_off + 24 + opt_sz;
                for (int i = 0; i < nsec; i++) {
                    uint32_t vsz = *(uint32_t *)(sh + 8);
                    uint32_t va  = *(uint32_t *)(sh + 12);
                    uint32_t rsz = *(uint32_t *)(sh + 16);
                    uint32_t ra  = *(uint32_t *)(sh + 20);
                    if (rsz && vsz)
                        cpu_physical_memory_write(0x9FA00000ULL + va, pe + ra, rsz);
                    sh += 40;
                }
                /* Apply PE32+ base relocations: ImageBase is 0, so every
                 * DIR64 slot holds an RVA that must be biased by the load
                 * base 0x9FA000B8. */
                const uint64_t pe_base = 0x9FA00000ULL;
                uint8_t *sh2 = pe + pe_off + 24 + opt_sz;
                for (int i = 0; i < nsec; i++) {
                    uint32_t vsz = *(uint32_t *)(sh2 + 8);
                    uint32_t ra  = *(uint32_t *)(sh2 + 20);
                    uint32_t rsz = *(uint32_t *)(sh2 + 16);
                    if (vsz == 0x2000 && rsz >= 8 && memcmp(sh2, ".reloc", 6) == 0) {
                        uint32_t off = 0;
                        while (off + 8 <= rsz) {
                            uint32_t page = *(uint32_t *)(pe + ra + off);
                            uint32_t blk  = *(uint32_t *)(pe + ra + off + 4);
                            if (blk < 8 || off + blk > rsz) break;
                            for (uint32_t j = 8; j + 2 <= blk; j += 2) {
                                uint16_t e = *(uint16_t *)(pe + ra + off + j);
                                if ((e >> 12) == 10) {  /* IMAGE_REL_BASED_DIR64 */
                                    uint64_t addr = pe_base + page + (e & 0xFFF);
                                    uint64_t val;
                                    cpu_physical_memory_read(addr, &val, 8);
                                    val += pe_base;
                                    cpu_physical_memory_write(addr, &val, 8);
                                }
                            }
                            off += blk;
                        }
                        break;
                    }
                    sh2 += 40;
                }
                fprintf(stderr, "msm8998: HLE PBL loaded plaintext ABL PE (%ld B) @0x9FA00000\n", sz);
            }
            g_free(pe); fclose(fp);
        }
        if (!s->pbl_bootrom)
            s->entry = elf_entry;
    } else {
        s->entry = MSM8998_IMEM_BASE;
    }

    if (s->pbl_handoff) arm_register_smc_hook(msm8998_smc_hook);
    qemu_register_reset(msm8998_cpu_reset, s);
}

static bool msm8998_get_pbl_handoff(Object *obj, Error **errp)
{
    return MSM8998_MACHINE(obj)->pbl_handoff;
}
static void msm8998_set_pbl_handoff(Object *obj, bool value, Error **errp)
{
    MSM8998State *m = MSM8998_MACHINE(obj);
    m->pbl_handoff = value;
}

static char *msm8998_get_abl_flash(Object *obj, Error **errp)
{
    return MSM8998_MACHINE(obj)->abl_flash;
}
static void msm8998_set_abl_flash(Object *obj, const char *value, Error **errp)
{
    MSM8998State *m = MSM8998_MACHINE(obj);
    g_free(m->abl_flash);
    m->abl_flash = g_strdup(value);
}

static char *msm8998_get_fb_chardev(Object *obj, Error **errp)
{
    return MSM8998_MACHINE(obj)->fb_chardev;
}
static void msm8998_set_fb_chardev(Object *obj, const char *value, Error **errp)
{
    MSM8998State *s = MSM8998_MACHINE(obj);
    g_free(s->fb_chardev);
    s->fb_chardev = g_strdup(value);
}

static char *msm8998_get_abl_pe(Object *obj, Error **errp)
{
    return MSM8998_MACHINE(obj)->abl_pe;
}
static void msm8998_set_abl_pe(Object *obj, const char *value, Error **errp)
{
    MSM8998State *s = MSM8998_MACHINE(obj);
    g_free(s->abl_pe);
    s->abl_pe = g_strdup(value);
}

static bool msm8998_get_fb_harness(Object *obj, Error **errp)
{
    return MSM8998_MACHINE(obj)->fastboot_harness;
}
static void msm8998_set_fb_harness(Object *obj, bool value, Error **errp)
{
    MSM8998_MACHINE(obj)->fastboot_harness = value;
}

static char *msm8998_get_pbl_bootrom(Object *obj, Error **errp)
{
    return MSM8998_MACHINE(obj)->pbl_bootrom;
}
static void msm8998_set_pbl_bootrom(Object *obj, const char *value, Error **errp)
{
    MSM8998State *m = MSM8998_MACHINE(obj);
    g_free(m->pbl_bootrom);
    m->pbl_bootrom = g_strdup(value);
}
static char *msm8998_get_emmc_image(Object *obj, Error **errp)
{
    return MSM8998_MACHINE(obj)->emmc_image;
}
static void msm8998_set_emmc_image(Object *obj, const char *value, Error **errp)
{
    MSM8998State *m = MSM8998_MACHINE(obj);
    g_free(m->emmc_image);
    m->emmc_image = g_strdup(value);
}

static void msm8998_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    fprintf(stderr, "MSM8998 class_init mc->name=%s\n", mc->name ? mc->name : "(null)");
    mc->desc = "Qualcomm MSM8998 / APQ8098 (Quest 1) HLE PBL";
    mc->init = msm8998_init;
    object_class_property_add_str(oc, "abl-pe",
                                  msm8998_get_abl_pe,
                                  msm8998_set_abl_pe);
    object_class_property_add_bool(oc, "fastboot-harness",
                                   msm8998_get_fb_harness,
                                   msm8998_set_fb_harness);
    object_class_property_add_bool(oc, "pbl-handoff",
                                   msm8998_get_pbl_handoff,
                                   msm8998_set_pbl_handoff);
    object_class_property_add_str(oc, "abl-flash",
                                  msm8998_get_abl_flash,
                                  msm8998_set_abl_flash);
    object_class_property_add_str(oc, "fb-chardev",
                                  msm8998_get_fb_chardev,
                                  msm8998_set_fb_chardev);
    object_class_property_add_str(oc, "pbl-bootrom",
                                  msm8998_get_pbl_bootrom,
                                  msm8998_set_pbl_bootrom);
    object_class_property_add_str(oc, "emmc-image",
                                  msm8998_get_emmc_image,
                                  msm8998_set_emmc_image);
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    mc->max_cpus = 1;
}

static const TypeInfo msm8998_type = {
    .name = TYPE_MSM8998_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(MSM8998State),
    .class_init = msm8998_class_init,
    .interfaces = aarch64_machine_interfaces,
};

static void msm8998_machine_init(void)
{
    fprintf(stderr, "MSM8998 registering type %s\n", msm8998_type.name);
    type_register_static(&msm8998_type);
}
type_init(msm8998_machine_init);
