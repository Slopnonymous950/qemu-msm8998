#!/usr/bin/env python3
"""Apply the real-PBL BootROM + simulated eMMC/SDCC changes to QEMU 10.2.1.

Run on a freshly patched /workspace/qemu-src (committed MSM8998 patch applied).
Idempotent: guard checks prevent double-application.
"""
import os
import sys

ROOT = os.environ.get("QEMU_SRC", "/workspace/qemu-src")


def patch(rel, replacements):
    p = os.path.join(ROOT, rel)
    s = open(p).read()
    for old, new in replacements:
        if new in s and old not in s:
            continue  # already applied
        assert old in s, f"missing in {rel}: {old[:80]!r}"
        assert s.count(old) == 1, f"not unique in {rel}: {old[:80]!r}"
        s = s.replace(old, new, 1)
    open(p, "w").write(s)
    print("patched", rel)


# 1. IC IALLU: bounded TB invalidation (excluding the BootROM page executing
#    the instruction), and advance PC / exit TB so TCG makes forward progress.
patch("target/arm/tcg/helper-a64.c", [(
"""void HELPER(msm_ic_iallu)(CPUARMState *env)
{
    tb_invalidate_phys_range(env_cpu(env), 0, 0xffffffffffffffffULL);
}""",
"""/* MSM8998 cache-accuracy HLE: IC IALLU invalidates cached TCG TBs so code
 * written by USB DMA (which does NOT invalidate TBs) becomes visible. */
void HELPER(msm_ic_iallu)(CPUARMState *env)
{
    /* Invalidate populated executable physical ranges, excluding the
     * BootROM page executing this instruction to avoid self-invalidation. */
    static const struct { tb_page_addr_t lo, hi; } ranges[] = {
        { 0x00000000ULL, 0x00300000ULL },
        { 0x0032A000ULL, 0x00400000ULL },
        { 0x14000000ULL, 0x14800000ULL },  /* OCIMEM / XBL */
        { 0x80000000ULL, 0xC0000000ULL },  /* DDR / ABL */
    };
    CPUState *cpu = env_cpu(env);
    for (size_t i = 0; i < ARRAY_SIZE(ranges); i++)
        tb_invalidate_phys_range(cpu, ranges[i].lo, ranges[i].hi);
}""")])

patch("target/arm/tcg/translate-a64.c", [(
"""    if (ri->type & ARM_CP_MSM_ICIALLU) {
        gen_helper_msm_ic_iallu(tcg_env);
        return;
    }""",
"""    if (ri->type & ARM_CP_MSM_ICIALLU) {
        gen_helper_msm_ic_iallu(tcg_env);
        gen_a64_update_pc(s, 4);
        tcg_gen_exit_tb(NULL, 0);
        return;
    }""")])

# 2. Machine state, MMIO, GCC, QTimer, SDCC/eMMC, real PBL BootROM.
p = os.path.join(ROOT, "hw/arm/msm8998.c")
s = open(p).read()
if "MSM8998Sdcc" not in s:

    s = s.replace("#define MSM8998_IMEM_SIZE     (8 * MiB)",
                  "#define MSM8998_IMEM_SIZE     (16 * MiB)", 1)

    s = s.replace("""    bool pbl_handoff;
    char *abl_flash;
    char *fb_chardev;
} MSM8998State;""",
"""    bool pbl_handoff;
    bool pbl_loaded;
    uint32_t qtimer_ctrl;
    uint32_t qtimer_reload;
    int64_t qtimer_start_ns;
    char *abl_flash;
    char *fb_chardev;
    char *pbl_bootrom;
    char *emmc_image;
} MSM8998State;

/* GCC clock-controller register file (0x100000..0x1B0000) */
static uint32_t msm8998_gcc_regs[0xB0000 / 4];
static bool msm8998_gcc_start[0xB0000 / 4];""", 1)

    s = s.replace("""    /* GCC: CLK_CTL + 0x2c etc; return "clk on / reset deasserted" */
    if (off >= 0x00100000ULL && off < 0x001B0000ULL)
        return 0x0ULL;   /* GCC: no busy bits -> start/wait loops complete */""",
"""    /* GCC clock controller (0x100000..0x1B0000): backed register file.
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
    }""", 1)

    s = s.replace("""    if (off >= 0x00780000ULL && off < 0x00790000ULL) return 0x0ULL;""",
"""    if (off >= 0x00780000ULL && off < 0x00790000ULL) {
        if (off == 0x786070ULL) return 0x42ULL;  /* cold boot + eMMC/SDCC */
        return 0x0ULL;
    }""", 1)

    s = s.replace("""    if (off >= 0x17900000ULL && off < 0x17930000ULL) {
        return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) & 0xFFFFFFFFULL;
    }""",
"""    if (off >= 0x17900000ULL && off < 0x17930000ULL) {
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
    }""", 1)

    s = s.replace("""static void msm8998_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    qemu_log_mask""",
"""static void msm8998_mmio_write(void *opaque, hwaddr addr, uint64_t value,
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
    qemu_log_mask""", 1)

    s = s.replace("""static const MemoryRegionOps msm8998_mmio_ops = {""",
"""static uint64_t msm8998_mmio2_read(void *opaque, hwaddr addr, unsigned size)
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

static const MemoryRegionOps msm8998_mmio_ops = {""", 1)

    sdcc = r'''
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
        if ((value & 0x18007FFULL) == 0x18007FFULL || (value & 0x800000ULL))
            sdcc.status |= 0x40U;
        sdcc.status &= ~((uint32_t)value);
        break;
    default:
        break;
    }
}

'''
    marker = "/* RPM/SPMI status reads: bit0=0 means \"not busy\" so XBL's poll loops exit. */"
    assert marker in s
    s = s.replace(marker, sdcc + marker, 1)

    start = s.index("static uint64_t msm8998_rpm_mmio_read")
    end = s.index("static const MemoryRegionOps msm8998_rpm_mmio_ops", start)
    new_rpm = """static uint64_t msm8998_rpm_mmio_read(void *opaque, hwaddr addr, unsigned size)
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
"""
    s = s[:start] + new_rpm + s[end:]

    s = s.replace("""    memory_region_init_io(&s->iomem2, OBJECT(s), &msm8998_mmio_ops, s,
                          "msm8998.hle-mmio2", 0x130000ULL);""",
"""    memory_region_init_io(&s->iomem2, OBJECT(s), &msm8998_mmio2_ops, s,
                          "msm8998.hle-mmio2", 0x130000ULL);""", 1)

    init = """    /* Simulated eMMC boot-partition backing for SDCC @0x0C0A4000 */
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
                        fprintf(stderr, "msm8998: loaded eMMC image (%ld B)\\n", sz);
                    } else {
                        g_free(sdcc.media);
                        sdcc.media = NULL;
                    }
                }
                fclose(fp);
            } else {
                fprintf(stderr, "msm8998: eMMC image '%s' not found\\n", img);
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
                    fprintf(stderr, "msm8998: loaded real PBL BootROM (%ld B) @0x300000\\n", sz);
                    s->entry = 0x300000ULL;
                    s->pbl_loaded = true;
                } else {
                    g_free(rom);
                }
            }
            fclose(fp);
        }
    }

"""
    marker = "    /* HLE MMIO window */"
    assert marker in s
    s = s.replace(marker, init + marker, 1)

    # properties (string getters/setters)
    props = """static char *msm8998_get_pbl_bootrom(Object *obj, Error **errp)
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

"""
    marker = "static void msm8998_class_init(ObjectClass *oc, const void *data)"
    assert marker in s
    s = s.replace(marker, props + marker, 1)

    marker = """    object_class_property_add_str(oc, "fb-chardev",
                                  msm8998_get_fb_chardev,
                                  msm8998_set_fb_chardev);"""
    assert marker in s
    s = s.replace(marker, marker + """
    object_class_property_add_str(oc, "pbl-bootrom",
                                  msm8998_get_pbl_bootrom,
                                  msm8998_set_pbl_bootrom);
    object_class_property_add_str(oc, "emmc-image",
                                  msm8998_get_emmc_image,
                                  msm8998_set_emmc_image);""", 1)

    open(p, "w").write(s)
    print("patched hw/arm/msm8998.c (real PBL + SDCC/eMMC)")
