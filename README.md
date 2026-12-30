# msm8998-qemu

An **MSM8998 / APQ8098 (Meta Quest 1)** QEMU 10.2.1 machine with an **HLE PBL**
that loads the real `xbl.img` ELF and boots it, with **cache-accurate** DMA /
instruction-cache behaviour for reproducing and debugging the ABL fastboot
CVE-2021-1931 overflow offline (no physical headset required).

## Status

**Work in progress.** The custom `-M msm8998` machine builds and runs; HLE PBL
loads the real `xbl.img` at its linked VA addresses and XBL executes through its
reset handler (`0x14016000`) into clock/PRNG/MPM2/`sbl1_main` init. **XBL has
not yet reached ABL.** See [NOTES.md](NOTES.md) and [ROADMAP.md](ROADMAP.md).

## What this repo contains

| Path | Description |
|---|---|
| `patches/qemu-10.2.1-msm8998.patch` | Unified diff against QEMU v10.2.1: machine Kconfig/meson wiring + cache-accuracy TCG changes |
| `patches/qemu-10.2.1-msm8998-newfile.patch` | Adds `hw/arm/msm8998.c` (343 lines: HLE PBL, MMIO stubs, GICv2, PL011 UART) |
| `patches/msm8998.c` | Standalone copy of `hw/arm/msm8998.c` for reading |
| `scripts/elfmap.py` | Parse MBN/ELF64 PT_LOAD segments and read bytes by linked VA (used with `aarch64-linux-gnu-objdump`) |
| `NOTES.md` | Current technical state, exact addresses, MMIO values, IDA findings, active blocker |
| `ROADMAP.md` | Ordered milestones from current state to ABL fastboot in QEMU |
| `GOALS.md` | Concrete, checkable goals / definition of done |

## Cache-accuracy design

Real MSM8998 USB DMA writes bypass the CPU's instruction cache, so code injected
via the CVE-2021-1931 overflow is **not visible** until the guest executes cache
maintenance (`DC CIVAC` + `IC IALLU`). Stock QEMU is not coherent and does not
emulate caches, so we patch TCG:

- `IC IALLU` (`target/arm/helper.c`, `tcg/translate-a64.c`, `tcg/helper-a64.c`)
  is changed from a NOP to a helper calling `tb_invalidate_phys_range(...)`.
- The (to-be-added) USB gadget writes DMA data with `dma_memory_write()` and
  deliberately **does not** call `tb_invalidate_phys_range()`, leaving stale TCG
  translation blocks — exactly modelling the real stale-icache failure.

This lets us test `cache_maint.py`-style payloads deterministically: payloads
without `IC IALLU` are ignored, payloads with it execute.

## Building

```bash
git clone --depth 1 --branch v10.2.1 https://github.com/qemu/qemu.git qemu-src
cd qemu-src
git apply /path/to/this/repo/patches/qemu-10.2.1-msm8998.patch
git apply /path/to/this/repo/patches/qemu-10.2.1-msm8998-newfile.patch
./configure --target-list=aarch64-softmmu --enable-debug --disable-docs --disable-tools
ninja -C build qemu-system-aarch64
```

Build dependencies: `build-essential ninja-build meson libglib2.0-dev
libpixman-1-dev zlib1g-dev libslirp-dev libfdt-dev`.

## Booting XBL

```bash
build/qemu-system-aarch64 -M msm8998 -cpu cortex-a53 \
  -kernel /path/to/xbl.img -nographic \
  -d int,unimp,cpu -D boot.log -no-reboot
```

Debugging tools: `aarch64-linux-gnu-as` / `aarch64-linux-gnu-objdump`,
`scripts/elfmap.py`, and IDA (`ARM` processor module) on `xbl.img`.

## Safety

This is a research emulator. It contains no signing bypasses for production
devices, touches no physical hardware, and is intended for offline analysis of
firmware you own.

## License

QEMU patches inherit QEMU's GPL-2.0 license. Original scripts/notes: GPL-3.0-or-later.
