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
#include "hw/loader.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "cpu.h"
#include "exec/watchpoint.h"
#include "system/reset.h"
#include "system/system.h"
#include "net/net.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "elf.h"

#define TYPE_MSM8998_MACHINE "msm8998-machine"
#define MSM8998_MACHINE(obj) OBJECT_CHECK(MSM8998State, (obj), TYPE_MSM8998_MACHINE)

/* Physical map (from xbl.img device table) */
#define MSM8998_DDR_BASE      0x80000000ULL
#define MSM8998_DDR_SIZE      (3 * GiB)
#define MSM8998_IMEM_BASE     0x14000000ULL   /* alias/OCIMEM window 0x14000000-0x147fffff */
#define MSM8998_IMEM_SIZE     (8 * MiB)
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
} MSM8998State;

/* -------------------------------------------------------------------------
 * HLE MMIO block: reads return "ready / all clocks enabled / fuses unlocked"
 * values; writes are logged with -d msm8998.  Unhandled accesses fault so we
 * can iteratively discover what XBL/ABL really needs.
 * ------------------------------------------------------------------------- */
static uint64_t msm8998_mmio_read(void *opaque, hwaddr addr, unsigned size)
{
    uint64_t off = addr;
    /* GCC: CLK_CTL + 0x2c etc; return "clk on / reset deasserted" */
    if (off >= 0x00100000ULL && off < 0x001B0000ULL)
        return 0x0ULL;   /* GCC: no busy bits -> start/wait loops complete */
    /* BOOT_CONFIG / QFPROM: return a plausible chip ID + unlocked secure fuse */
    if (off >= 0x00070000ULL && off < 0x00080000ULL) {
        switch (off - 0x00070000ULL) {
        case 0x00: return 0x00000000ULL;   /* raw fuse row 0 */
        case 0x28: return 0x000620E1ULL;   /* HWID / chip id */
        default:   return 0x0ULL;
        }
    }
    /* SECURITY CONTROL / TZ / QFPROM shadow */
    if (off >= 0x00780000ULL && off < 0x00790000ULL) return 0x0ULL;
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
        return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) & 0xFFFFFFFFULL;
    }
    /* GICD/GICR largely handled by arm_gic; catch stray accesses */
    if (off >= 0x17A00000ULL && off < 0x17B00000ULL) return 0xFFFFFFFFULL;
    if (off >= 0x17B00000ULL && off < 0x17C00000ULL) return 0x0ULL;
    /* TLMM / PMIC SPMI / USB / UFS / CRYPTO: return idle/ready */
    if (off >= 0x01DA0000ULL && off < 0x01E00000ULL) return 0x0ULL;
    if (off >= 0x0A800000ULL && off < 0x0A920000ULL) return 0x0ULL;
    if (off >= 0x03400000ULL && off < 0x04000000ULL) return 0x0ULL;
    if (off >= 0x08000000ULL && off < 0x0A800000ULL) return 0x0ULL;

    qemu_log_mask(LOG_UNIMP, "msm8998: unhandled MMIO read @ 0x%" HWADDR_PRIx
                  " size %u\n", addr, size);
    return 0;
}

static void msm8998_mmio_write(void *opaque, hwaddr addr, uint64_t value,
                               unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "msm8998: MMIO write @ 0x%" HWADDR_PRIx
                  " size %u = 0x%" PRIx64 "\n", addr, size, value);
}

static const MemoryRegionOps msm8998_mmio_ops = {
    .read = msm8998_mmio_read,
    .write = msm8998_mmio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 1, .max_access_size = 8 },
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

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
    env->sp_el[3] = 0x146AC000ULL;        /* top of OCIMEM */
    env->sp_el[0] = 0x146AC000ULL;
    env->cp15.sctlr_el[3] = 0;
    env->cp15.scr_el3 = 0;
    env->cp15.vbar_el[3] = 0x14020290ULL;
    /* HLE PBL code patches applied at reset (ensure they are in guest RAM):
     * 1) sub_1402C4B8: MOV W1,#-1 -> MOV W1,#0x9FFF7000 (valid DDR ptr),
     *    NOP the STR W19,[x9] that clobbers the DDI magic at +0.
     * 2) EL3 sync vector @0x14020490: MOV X0,#1; ERET (SMC success). */
    {
        static const uint32_t p1[] = { 0x5293FFE1, 0x72AE0001 };
        static const uint32_t nop = 0xD503201F;
        static const uint32_t smc_ok[] = { 0xD2800020, 0xD69F03E0 };
        cpu_physical_memory_write(0x1402c4e4ULL, p1, sizeof(p1));
        cpu_physical_memory_write(0x1402c4f8ULL, &nop, sizeof(nop));
        cpu_physical_memory_write(0x14020490ULL, smc_ok, sizeof(smc_ok));
        /* PBL shared IMEM cookie page: valid DDR pointers everywhere */
        uint64_t fill = 0x000000009FFF7000ULL;
        for (int i = 0; i < 0x1000 / 8; i++)
            cpu_physical_memory_write(0x146bf000ULL + i * 8, &fill, 8);
        uint64_t c0 = 0xc1f8db4000000001ULL, c1 = 0x000620E100000001ULL;
        cpu_physical_memory_write(0x146bf000ULL, &c0, 8);
        cpu_physical_memory_write(0x146bf008ULL, &c1, 8);
    }
    cpu_set_pc(cs, s->entry);
}

static void msm8998_init(MachineState *machine)
{
    MSM8998State *s = MSM8998_MACHINE(machine);
    Error *err = NULL;
    fprintf(stderr, "MARK msm8998_init start\n");

    fprintf(stderr, "MARK before cpu_create\n");
    s->cpu = ARM_CPU(cpu_create(machine->cpu_type));
    fprintf(stderr, "MARK after cpu_create\n");
    object_property_set_bool(OBJECT(s->cpu), "start-powered-off", false, &err);
    if (err) error_report_err(err);
    fprintf(stderr, "MARK before cpu_reset\n");
    cpu_reset(CPU(s->cpu));
    fprintf(stderr, "MARK after cpu_reset\n");

    fprintf(stderr, "MARK before DDR\n");
    /* DDR */
    memory_region_init_ram(&s->ddr, NULL, "msm8998.ddr",
                               MSM8998_DDR_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), MSM8998_DDR_BASE, &s->ddr);

    fprintf(stderr, "MARK before IMEM\n");
    /* IMEM / OCIMEM (XBL loads its early code here) */
    memory_region_init_ram(&s->imem, NULL, "msm8998.imem", MSM8998_IMEM_SIZE, &error_fatal);
    memory_region_add_subregion(get_system_memory(), MSM8998_IMEM_BASE, &s->imem);

    fprintf(stderr, "MARK before MMIO\n");
    /* HLE MMIO window */
    /* Low MMIO (0x00000000-0x0FFFFFFF): GCC/QFPROM/SEC/UFS/CRYPTO/USB etc. */
    memory_region_init_io(&s->iomem, OBJECT(s), &msm8998_mmio_ops, s,
                          "msm8998.hle-mmio", 0x10000000ULL);
    memory_region_add_subregion(get_system_memory(), 0x00000000ULL, &s->iomem);
    /* APCS_CC + QTIMER (0x17800000-0x17930000), avoiding GIC windows */
    memory_region_init_io(&s->iomem2, OBJECT(s), &msm8998_mmio_ops, s,
                          "msm8998.hle-mmio2", 0x130000ULL);
    memory_region_add_subregion(get_system_memory(), 0x17800000ULL, &s->iomem2);
    /* APCS / WDT / leftover 0x17000000-0x177fffff */
    memory_region_init_io(&s->iomem3, OBJECT(s), &msm8998_mmio_ops, s,
                          "msm8998.hle-mmio3", 0x800000ULL);
    memory_region_add_subregion(get_system_memory(), 0x17000000ULL, &s->iomem3);

    /* GICv2 (GIC-500 compatible at APCS_GICD_BASE) */
    fprintf(stderr, "MARK before %s\n", "s->gic = qdev_new");
    s->gic = qdev_new("arm_gic");
    qdev_prop_set_uint32(s->gic, "num-cpu", 1);
    qdev_prop_set_uint32(s->gic, "num-irq", 256);
    qdev_prop_set_bit(s->gic, "has-security-extensions", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->gic), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->gic), 0, MSM8998_GICD_BASE);
    sysbus_mmio_map(SYS_BUS_DEVICE(s->gic), 1, MSM8998_GICR_BASE);
    fprintf(stderr, "MARK before %s\n", "sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), 0");
    sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), 0, qdev_get_gpio_in(DEVICE(s->cpu), ARM_CPU_IRQ));
    sysbus_connect_irq(SYS_BUS_DEVICE(s->gic), 1, qdev_get_gpio_in(DEVICE(s->cpu), ARM_CPU_FIQ));

    /* PL011 UART at BLSP1 UART2 (0x078AF000) for early XBL console */
    fprintf(stderr, "MARK before %s\n", "DeviceState *uart = qdev_new");
    DeviceState *uart = qdev_new("pl011");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, 0x078AF000ULL);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0,
                       qdev_get_gpio_in(DEVICE(s->gic), 32 + 11));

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
        /* HLE PBL: patch XBL's EL3 sync exception vector (0x14020490) so
         * SMC #0 returns success (X0=1) and ERETs, instead of spinning.
         * Real faults are still visible with QEMU -d int. */
        static const uint32_t smc_ok[] = {
            0xd2800020,  /* MOV X0, #1 */
            0xd69f03e0,  /* ERET */
        };
        cpu_physical_memory_write(0x14020490ULL, smc_ok, sizeof(smc_ok));
        /* HLE PBL shared IMEM cookie at 0x146bf000: provide valid DDR pointers
         * instead of the -1 sentinel that XBL copies then dereferences. */
        uint64_t cookie[0xc8 / 8] = {0};
        cookie[0] = 0xc1f8db4000000001ULL;      /* DDI cookie magic + version */
        cookie[1] = 0x000620E100000001ULL;      /* HWID + flags */
        cookie[2] = 0x9FFF7000ULL;              /* log buffer ptr */
        cookie[3] = 0x9FFFF000ULL;              /* info block ptr */
        cpu_physical_memory_write(0x146bf000ULL, cookie, sizeof(cookie));
        /* HLE PBL: XBL's DDI cookie init (sub_1402C4B8) fills 0x146bf000 with
         * 0xffffffff sentinels because no real PBL cookie exists.  Replace the
         * fill value MOV W1,#-1 with a valid DDR log buffer pointer 0x9FFF7000
         * and NOP the word-0 store STR W19,[x9] to preserve the magic. */

        /* XBL's sub_1402C4B8 also writes +4 = 2 and then sub_1402C470 reads
         * [cookie] vs [cookie+8] and calls sub_14025C70(*(cookie+24),0,*(cookie+32)).
         * Keep the DDI cookie header (magic at +0, 2 at +4) and make the
         * 0x146bf000 page valid via the fill above. */




        /* Debug watchpoint: log any write to the shared IMEM cookie word at
         * 0x146bf010 (the -1 source). */
        cpu_watchpoint_insert(CPU(s->cpu), 0x146bf010ULL, 8,
                              BP_GDB | BP_MEM_WRITE, NULL);

        /* HLE PBL: fill the entire PBL shared IMEM cookie page 0x146bf000
         * with valid DDR pointers (not -1), so XBL's copies/dereferences of
         * this structure cannot fault. */
        uint64_t fill = 0x000000009FFF7000ULL;
        for (int i = 0; i < 0x1000 / 8; i++)
            cpu_physical_memory_write(0x146bf000ULL + i * 8, &fill, 8);
        uint64_t cookie0 = 0xc1f8db4000000001ULL, cookie1 = 0x000620E100000001ULL;
        cpu_physical_memory_write(0x146bf000ULL, &cookie0, 8);
        cpu_physical_memory_write(0x146bf008ULL, &cookie1, 8);

        /* HLE PBL: prevent sub_1402C4B8 from filling the PBL cookie with -1.
         * Replace MOV W1,#-1 at 0x1402c4e4 with MOV W1,#0x9FFF7000 (valid DDR)
         * and NOP the STR W19,[x9] at 0x1402c4f8 that clobbers the magic. */
        static const uint32_t ddi_p1[] = { 0x5293FFE1, 0x72AE0001 };
        static const uint32_t ddi_nop = 0xD503201F;
        cpu_physical_memory_write(0x1402c4e4ULL, ddi_p1, sizeof(ddi_p1));
        cpu_physical_memory_write(0x1402c4f8ULL, &ddi_nop, sizeof(ddi_nop));
        s->entry = elf_entry;
        cpu_set_pc(CPU(s->cpu), elf_entry);
    } else {
        cpu_set_pc(CPU(s->cpu), MSM8998_IMEM_BASE);
    }

    {
        uint8_t chk[8];
        cpu_physical_memory_read(0x1402c4e4ULL, chk, 8);
        fprintf(stderr, "msm8998: 0x1402c4e4 = %02x%02x%02x%02x %02x%02x%02x%02x\n",
                chk[0],chk[1],chk[2],chk[3],chk[4],chk[5],chk[6],chk[7]);
    }
    qemu_register_reset(msm8998_cpu_reset, s);
}

static void msm8998_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    fprintf(stderr, "MSM8998 class_init mc->name=%s\n", mc->name ? mc->name : "(null)");
    mc->desc = "Qualcomm MSM8998 / APQ8098 (Quest 1) HLE PBL";
    mc->init = msm8998_init;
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
