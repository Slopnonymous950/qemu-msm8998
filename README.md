# qemu-msm8998

QEMU 10.2.1 machine `msm8998` with an HLE PBL (Primary Boot Loader) that loads a
real Qualcomm MSM8998 / APQ8098 XBL ELF and hands off to a decrypted ABL
LinuxLoader PE32, with cache-accurate DMA / `IC IALLU` behaviour for firmware
research.

## Status

- HLE PBL loads XBL at its linked VAs and executes `sbl1_main`.
- HLE PBL loads a decrypted ABL LinuxLoader PE32 at its true linked base
  `0x9FA00000` and applies PE32+ `DIR64` base relocations (`ImageBase = 0`).
  Note: IDA addresses for the ABL ELF64-wrapper DB are `runtime + 0xB8`.
- Default mode enters EDK2 `_ModuleEntryPoint` (`0x9FA01000`) and executes
  328 distinct ABL PCs with 4 exceptions; `fastboot-harness=on` enters
  `Qcom_FastbootUsbDeviceStart` (`0x9FA2E8A8`) and executes 322 distinct ABL
  PCs with 4 exceptions.
- HLE EFI tables provide Boot/Runtime Services, GetMemoryMap, EFI variable
  stubs, canary (`0xC0C0C0C0`), pool allocator, and a USB30_PRIM TCP gadget.
  Full DXE BlockIo/GPT/partition-variable state is still needed for ABL to
  enter `Qcom_QueueUsbReceive` and answer `getvar:unlocked`.
- `-M msm8998,pbl-handoff=on` exercises XBL's native SBL1-to-ABL load path:
  XBL reads the ABL flash image and issues PBL auth SMCs `0x82000210..212`,
  then requires PBL's runtime-synthesised config database (no partition in
  flash contains it) to clear `boot_elf_loader.c:545`.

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
`Qcom_FastbootUsbDeviceStart` (`0x9FA2E8A8`), which calls
`Qcom_FastbootInitialize` and then enters `Qcom_QueueUsbReceive`; default
(`off`) enters `_ModuleEntryPoint` (`0x9FA01000`).

Optional `-M msm8998,pbl-handoff=on,abl-flash=<abl ELF image>` enables the HLE
PBL SMC hook and XBL's native flash/ELF load path (see `NOTES.md`).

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
