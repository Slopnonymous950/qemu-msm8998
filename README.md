# qemu-msm8998

QEMU 10.2.1 machine `msm8998` with an HLE PBL (Pre-Boot Loader) that loads a
real Qualcomm MSM8998 / APQ8098 XBL ELF and hands off to a decrypted ABL
LinuxLoader PE32, with cache-accurate DMA / `IC IALLU` behaviour for firmware
research.

## Status

- HLE PBL loads XBL at its linked VAs and executes `sbl1_main`.
- HLE PBL loads a decrypted ABL LinuxLoader PE at `0x9FA000B8` and hands off to
  its EDK2 `_ModuleEntryPoint` at `0x9FA010B8`.
- 73–105 distinct ABL PCs execute (EDK2 constructors / init). ABL currently
  terminates in its DXE-core `EFI_NOT_FOUND` dead loop because the minimal HLE
  EFI_SYSTEM_TABLE does not yet provide a full HOB list / Boot Services / PCD
  database. Full fastboot is the next milestone.

## Contents

- `patches/qemu-10.2.1-msm8998.patch` — Kconfig/meson wiring + TCG cache patch
- `patches/qemu-10.2.1-msm8998-newfile.patch` — adds `hw/arm/msm8998.c`
- `patches/msm8998.c` — readable copy of the machine source
- `scripts/elfmap.py` — parse MBN/ELF64 PT_LOAD segments, read by linked VA
- `NOTES.md`, `ROADMAP.md`, `GOALS.md`

## Build

```bash
git clone --depth 1 --branch v10.2.1 https://github.com/qemu/qemu.git qemu-src
cd qemu-src
git apply /path/to/qemu-msm8998/patches/qemu-10.2.1-msm8998.patch
git apply /path/to/qemu-msm8998/patches/qemu-10.2.1-msm8998-newfile.patch
./configure --target-list=aarch64-softmmu --enable-debug --disable-docs --disable-tools
ninja -C build qemu-system-aarch64
```

Requires `build-essential ninja-build meson libglib2.0-dev libpixman-1-dev
zlib1g-dev libslirp-dev libfdt-dev`.

## Run

```bash
build/qemu-system-aarch64 -M msm8998,abl-pe=/path/to/abl_pe.bin \
  -cpu cortex-a53 -kernel /path/to/xbl.img -nographic \
  -d int,unimp,cpu -D boot.log -no-reboot
```

USB30_PRIM TCP gadget: pass `-M msm8998,fb-chardev=fb` together with
`-chardev socket,id=fb,host=127.0.0.1,port=12345,server=on,wait=off`. Guest MMIO
`0x0A800000+0x00/0x04` drains host bulk-OUT bytes, `+0x08` sends bulk-IN bytes
to the host, `+0x0C` reports ready. `scripts/fb_tcp.py` is a minimal client.

Optional `-M msm8998,fastboot-harness=on` hands off directly to ABL's
`Qcom_FastbootInitialize` (0x9FA30250) with pre-initialised fastboot globals,
bypassing EDK2 DXE init; default (`off`) enters `_ModuleEntryPoint`
(0x9FA010B8) and runs 469 distinct ABL PCs.

`xbl.img` is the real XBL ELF64; `abl-pe.bin` is the decrypted LinuxLoader PE32
(standard `MZ` header). Do not pass the encrypted `_elf64.bin` / `_fv.bin` ABL
images — those start with a Qualcomm encrypted-blob header.

## Cache model

- USB DMA (to be added) writes directly into guest RAM **without** calling
  `tb_invalidate_phys_range()`, modelling MSM8998's non-coherent DMA.
- `IC IALLU` is patched from a TCG NOP into a helper that calls
  `tb_invalidate_phys_range()`, so DMA-written instructions stay stale until
  guest cache maintenance runs.

## License

QEMU patches inherit QEMU's GPL-2.0 license. Scripts/docs: GPL-3.0-or-later.
