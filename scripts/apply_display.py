#!/usr/bin/env python3
"""Add an MSM8998 HLE MDP/framebuffer display (VNC) to /workspace/qemu-src.

Registers a QEMU QemuConsole with a DisplaySurface fed from guest DDR at the
framebuffer address programmed by ABL's MDP/UEFI GOP driver, plus a periodic
refresh timer so VNC always shows the current screen.
"""
import os

ROOT = os.environ.get("QEMU_SRC", "/workspace/qemu-src")
p = os.path.join(ROOT, "hw/arm/msm8998.c")
s = open(p).read()
if "msm8998_gfx_update" in s:
    print("display already applied")
    raise SystemExit(0)

# includes
s = s.replace('#include "elf.h"',
              '#include "elf.h"\n#include "ui/console.h"', 1)

# state fields
s = s.replace("""    char *pbl_bootrom;
    char *emmc_image;
} MSM8998State;""",
"""    char *pbl_bootrom;
    char *emmc_image;
    QemuConsole *con;
    DisplaySurface *ds;
    QEMUTimer *gfx_timer;
    hwaddr fb_addr;
    uint32_t fb_width, fb_height;
} MSM8998State;""", 1)

# Graphics / HLE MDP block inserted after SDCC model
gfx = r'''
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

'''
marker = "/* RPM/SPMI status reads: bit0=0 means \"not busy\" so XBL's poll loops exit. */"
assert marker in s
s = s.replace(marker, gfx + marker, 1)

# init: register display, MDP MMIO and refresh timer
init_marker = "    /* GICv2 (GIC-500 compatible at APCS_GICD_BASE) */"
assert init_marker in s
init_code = """    /* HLE MDP + VNC framebuffer display */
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

"""
s = s.replace(init_marker, init_code + init_marker, 1)
open(p, "w").write(s)
print("applied HLE MDP/VNC display")
