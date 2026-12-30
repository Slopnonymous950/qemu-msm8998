# MSM8998 QEMU emulator — handoff notes (2026-12-30)

**Note for the next agent:** user requests thought blocks to be denoted with
`<thought>...</thought>`.

## Objective
Build an MSM8998/APQ8098 QEMU machine with an HLE PBL that boots the real
`xbl.img` → ABL, with **cache-accurate** behaviour (USB DMA writes leave stale
TCG translation blocks; `IC IALLU` invalidates them), so we can debug crashes
offline instead of blind per-boot probing on the physical headset.

## Files created so far

- `/workspace/qemu-msm8998/elfmap.py` — parses MBN/ELF64 PT_LOAD segments and
  provides `read_va()`; used to disassemble XBL at its linked addresses.
- `/tmp/opencode/qemu-src/` — QEMU v10.2.1 source (shallow git clone), configured
  in `/tmp/opencode/qemu-src/build` via:
  `./configure --target-list=aarch64-softmmu --enable-debug --disable-docs --disable-tools`
  Baseline QEMU built cleanly (`ninja -C build qemu-system-aarch64`).
  **All edits below are in this source tree; copy them to `/workspace/qemu-msm8998/` if needed.**
- `/tmp/opencode/qemu-src/hw/arm/msm8998.c` — new `msm8998` machine (registered
  and visible in `-M help` as `msm8998 Qualcomm MSM8998 / APQ8098 (Quest 1) HLE PBL`).
- `/tmp/opencode/qemu-src/hw/arm/Kconfig` — added `config MSM8998` (depends TCG && AARCH64,
  selects ARM_GIC, PL011, UNIMP).
- `/tmp/opencode/qemu-src/hw/arm/meson.build` — added `msm8998.c` under `CONFIG_MSM8998`.
- Cache accuracy patch in QEMU TCG:
  - `target/arm/cpregs.h`: `ARM_CP_MSM_ICIALLU = 1 << 30` flag.
  - `target/arm/helper.c`: `IC_IALLU` sysreg `.type = ARM_CP_NOP | ARM_CP_MSM_ICIALLU`.
  - `target/arm/tcg/translate-a64.c`: before `switch (ri->type & ARM_CP_SPECIAL_MASK)`,
    `if (ri->type & ARM_CP_MSM_ICIALLU) { gen_helper_msm_ic_iallu(tcg_env); return; }`
  - `target/arm/tcg/helper-a64.h`: `DEF_HELPER_1(msm_ic_iallu, void, env)`.
  - `target/arm/tcg/helper-a64.c`: added `#include "exec/translation-block.h"` and
    `void HELPER(msm_ic_iallu)(CPUARMState *env) { tb_invalidate_phys_range(env_cpu(env), 0, 0xffffffffffffffffULL); }`
  This makes guest `IC IALLU` actually flush cached TCG TBs. USB DMA (to be added)
  will call `dma_memory_write` WITHOUT `tb_invalidate_phys_range`, so DMA-written
  code stays stale until the guest executes `IC IALLU` — matching real MSM8998.

## XBL blob facts (`/workspace/research/quest1_tz/xbl.img`)
- 4,149,248 B (0x3f5000), **unencrypted linked ELF64 AArch64**, e_entry `0x14020290`.
- PH0 is a Qualcomm MBNv5/ELF hash header (0x3c0 B). 14 PT_LOAD segments:
  - `0x14699000` OCIMEM, `0x14015000`–`0x14065150` IMEM, `0x1408e000`–`0x140aa530`,
    `0x9fc00000`–`0x9fdb5800` DDR, `0x85e35000`–`0x85e7bad8` DDR, etc.
  - `0x14020290` is the ARM64 vector table: `B 0x14020298; B 0x14016000` —
    the real reset handler is **`0x14016000`** (mapped in PH3).
- Built-in MMIO device table in XBL at file offset `0xb3f00`–`0xb4f00` (critical!):
  ```
  BOOT_CONFIG/QFPROM 0x00070000 0x00010000
  GCC CLK CTL        0x00100000 0x000B0000
  RPM MSG RAM        0x00778000 0x00008000
  SECURITY CONTROL   0x00780000 0x00007000
  PRNG_CFG_PRNG      0x00790000 0x00010000
  UFS UFS REGS       0x01DA0000 0x00020000
  CRYPTO0            0x01DC0000 0x00040000
  TLMM CSR           0x03400000 0x00C00000
  PMIC ARB SPMI      0x08000000 0x02800000
  USB30_PRIM         0x0A800000 0x0011B000
  APCS_CC            0x17800000 0x00100000
  QTIMER             0x17900000 0x00030000
  APCS_GIC500_GICD   0x17A00000 0x00010000
  APCS_GIC500_GICR   0x17B00000 0x00100000
  IMEM Cookie Base   0x146BF000 0x00001000
  Log Buffer         0x9FFF7000 0x00008000
  Info Blk           0x9FFFF000 0x00001000
  ```
- ABL blobs in `/workspace/research/quest1_tz/`:
  - `abl_1PASH9AG390016.elf` / `abl_16476800119700000.img` (274,432 B ELF64, entry `0x9FA00000`)
  - `q1_16476800119700000_linuxloader.pe` (630,788 B, maps at `0x9FA000B8 + PE_off`)
  - `tz.mbn` (1,921,024 B v50 TZ, IDA `tz.mbn.i64`)

## Boot progress (2026-12-30) — XBL IS EXECUTING
All QEMU 10.2 API issues are fixed; `msm8998` compiles and XBL boots into its
init code (`0x14020290` → `0x14020298` → `0x14016000` reset handler → deep into
IMEM/clock/PRNG init). Fixes applied in `/tmp/opencode/qemu-src/hw/arm/msm8998.c`:
- RAM owner = `NULL` (`memory_region_init_ram(..., NULL, ..., &error_fatal)`);
  removed `mc->default_ram_id`/`default_ram_size` (double RAMBlock registration).
- `TYPE_MSM8998_MACHINE "msm8998-machine"` + `.interfaces = aarch64_machine_interfaces`.
- `load_elf(..., ELFDATA2LSB, EM_AARCH64, 0, 0)` (12 args).
- `s->entry` saved in `msm8998_init`; `msm8998_cpu_reset` calls
  `cpu_set_pc(cs, s->entry)` (does NOT call `cpu_reset(cs)`, which clobbered PC to 0).
- HLE PBL state: `x0 = 0x146bf000` (shared IMEM cookie), `x1 = 0x000620e1` (HWID),
  `SP_EL3 = 0x146ac000`, `VBAR_EL3 = 0x14020290` (XBL vector table).
- MMIO split into 4 non-overlapping regions so nothing shadows IMEM at `0x14000000`:
  `0x00000000..0x0FFFFFFF`, `0x17000000..0x177FFFFF`, `0x17800000..0x1792FFFF`,
  GIC owns `0x17A00000`/`0x17B00000`.
- HLE MMIO read values discovered by debugging XBL spin loops:
  GCC window `0x00100000..0x001B0000` → `0` (avoids busy-bit spin);
  PRNG `0x00790000..0x007A0000` → `0x02000001` (bit25 ready + bit0 data ready);
  BOOT_CONFIG `0x00070000+0x28` → `0x000620E1`; QTIMER = virtual clock.
- HLE PBL patches XBL's EL3 sync exception vector at `0x14020490` with
  `MOV X0,#1; ERET` so `SMC #0` (e.g. `0x82000310` from `0x146ae024`) returns
  success. Real faults still logged by `-d int`.

Run command:
```
cd /workspace/qemu-msm8998
/tmp/opencode/qemu-src/build/qemu-system-aarch64 -M msm8998 -cpu cortex-a53 \
  -kernel /workspace/research/quest1_tz/xbl.img -nographic \
  -d int,unimp,cpu -D boot2.log -no-reboot
```

## Latest status (2026-12-30, after IDA decomp)
`boot3.log` (`-d in_asm,cpu`) pinned the origin: at `PC=0x140543c8` (64-bit
word-copy loop with `X1 = 0x146bf008` / `0x146bf010`, the **PBL shared IMEM
cookie structure**), `X13 = ffffffffffffffff` is loaded from `0x146bf010` and
copied to `0x1407f2a0`; later `0x1405446c: LDRB W9,[X1],#1` faults with
`FAR=0xffffffffffffffff`. `0x146BF000` is **IMEM RAM** (mapped by our 8 MiB
IMEM region at `0x14000000`), not MMIO — `load_elf` leaves it zero, and XBL
itself wrote `-1` as a "no buffer" sentinel into that shared cookie field then
tried to copy from it.

**Fix to try next:** after `load_elf`, pre-initialise the PBL shared IMEM
cookie at `0x146bf000..0x146bffff` with a valid structure — replace `-1` at
`0x146bf010` with a valid DDR buffer pointer (e.g. `0x9FFF7000` log buffer or
`0x85e00000`) and set sane magic/version/HWID fields at `+0/+4/+8`. Inspect
XBL code around `0x140543a0` and caller `0x140546a4` for exact expected layout.

Also `boot2.log` showed `unhandled MMIO read @ 0xc16f0b4` and spin at
`0x140533ec` (X1=0xc16f0b4) on another path — also likely an uninitialized
pointer from the HLE shared data.

Remove the debug `MARK`/`fprintf` lines from `msm8998.c` once boot works.

## Next steps after the RAM-owner fix
1. Rebuild: `cd /tmp/opencode/qemu-src && ninja -C build qemu-system-aarch64`
2. Boot XBL with logging:
   ```
   /tmp/opencode/qemu-src/build/qemu-system-aarch64 -M msm8998 -cpu cortex-a53 \
     -kernel /workspace/research/quest1_tz/xbl.img -nographic \
     -d unimp,cpu,in_asm -D /workspace/qemu-msm8998/boot.log -no-reboot
   ```
   Iterate on unhandled MMIO reads/writes from `boot.log` — fill in `msm8998_mmio_read/write`
   (GCC clocks → `0xFFFFFFFF`, QFPROM → HWID `0x000620E1`, IMEM cookie, QTIMER, etc.)
   until XBL reaches its log buffer (`0x9FFF7000`) or the PL011 UART (`0x078AF000`).
   Add a monitor/periodic dump of `0x9FFF7000..0x9FFF7FFF` to read XBL's debug log.
3. Add a **custom USB30_PRIM gadget device** at `0x0A800000` (TCP socket ↔ guest DMA)
   that copies host bulk-OUT into guest RAM up to 16 MiB without bounds checks and
   completes only on short packet — this is what reproduces CVE-2021-1931 +
   stale-icache behaviour. Do NOT call `tb_invalidate_phys_range` on DMA writes.
4. Add **HLE NS SMC handler** (intercepts `SMC #0` in `cpu.c`/helper or via a
   custom ARM_CP / `tcg_gen` hook) for the ~10 v50 TZ NS whitelist IDs
   (`0x2000102`, `0x2000109`, `0x2000112`, `0x2000305`, `0x2000500/501/502`,
   `0x2000902`, `0x3400FA02`, `0x40000000`; see `EXPLOIT_PLAN.md` §Stage 2).
5. Once XBL loads ABL (`0x9FA00000`), load `abl_16476800119700000.img` and jump
   into fastboot; then test `cache_maint.py` / `q1_dl_probe.py` deterministically.

## Related files in `/workspace/research/quest1_tz/`
- `cache_maint.py` → `payload_cache_coherent.bin` (cache-coherent hook+stub)
- `q1_dl_probe.py` → `q1_dl_probe.bin` (`download:`-prefixed self-report probe)
- `q1_selfreport.py`, `arm64_asm.py`, `NOTES.md` (corrected: unlocked == locked layout),
  `EXPLOIT_PLAN.md`, `QUEST1_XPERABLE.md`.

## Physical device state
Wedged in USB receive state at bus 3 addr 114 (not crashed; needs power cycle).
Do not send more bulk-OUT until power-cycled. One large probe per fastboot boot.

## Latest status (2026-12-30, after IDA decompilation)
- `xbl.img` loaded in IDA with processor `ARM` (IDA 9.4's `arm.so` handles
  AArch64). 12 key functions named/typed: `sbl1_main(0x14020FB0)`,
  `ddi_cookie_init_magic(0x1402C4B8)`, `ddi_cookie_copy(0x1402C470)`,
  `memcpy8(0x14025C70)`, `memset8(0x14025CA8)`,
  `memcpy_generic(0x14054344)`, `memcpy_bounded(0x14054684)`,
  `pbl_memset_region(0x140164E0)`, `prng_get_words(0x1402D900)`,
  `prng_init(0x14035E54)`, `prng_read_words(0x14035EDC)`, `pmic_init(0x140271F8)`.
- `sbl1_main` decomp reveals the exact HLE PBL shared data contract at
  `pbl_cookie = x0 = 0x146bf000`:
  - `memcpy8(&unk_1407F290, pbl_cookie, 0xA8)` copies a 168-byte struct;
  - `qword_1407F280 = *(pbl_cookie + 24)`, `dword_1407F288 = *(pbl_cookie + 32)`;
  - `memcpy8(byte_14082B00, *(pbl_cookie + 80), 0x58)` — pointer at +80.
- `ddi_cookie_init_magic` (`0x1402C4B8`): checks `*(0x146bf000) != 0xC1F8DB40`;
  if mismatch, calls `memset8(0x146bf000, 0xFFFFFFFF, 0xC8)`, stores magic at +0
  and `2` at +4. Our HLE PBL writes the magic + a full page of `0x9FFF7000`,
  but XBL still calls `memset8(..., -1, 0xc8)` because `*(0x146bf000)` at *that*
  moment is not the magic (the `ddi_cookie_copy` path or init order differs).
- **Current observable state**: **0 Data Aborts** (the earlier `FAR=-1` crash is
  resolved). Boot stalls after `MMIO write @ 0x791104 = 0x2` in a spin at
  `0x1402e528` (`memset8` with `X1=0xffffffff`, `X2=0xb8`) and/or
  `0x140533ec` reading `0xc16f0b4`. The `-1` fill of `0x146bf000` is the root
  of both; fix by supplying a valid 0xA8-byte PBL shared data struct and making
  `ddi_cookie_init_magic` see the magic (or patching its `MOV W1,#-1` so it
  takes effect in TCG — note that our patch at `0x1402c4e4` was verified in RAM
  as `e1ff9352 0100ae72` yet the trace still showed `X1=-1` at `0x14025ca8`,
  indicating the `-1` came from a different caller / cached TB).
- No ABL load observed yet. There is a stalled background `-d exec,cpu` run;
  `grep -n "1402c4e4" /tmp/opencode/exec.log` shows one TB at `0x1402c4e4`
  followed by `0x1402e528` with `X1=-1, X2=0xb8`.

## MILESTONE REACHED (2026-12-30): XBL -> ABL control flow confirmed
- Root cause of earlier failed code patches found: `load_elf()` registers ROM
  blobs applied by `rom_reset` at VM start, which overwrote all
  `cpu_physical_memory_write` / `address_space_write` patches.  Fix: patch the
  ROM blob contents **in place** via `rom_ptr()` after `load_elf()`.  Monitor
  verified patched instructions at `0x14026938`, `0x1402c4e4`, `0x14020490`.
- DDI magic is in **low 32 bits** (`W8 == 0xC1F8DB40` at `0x146bf000`), so
  cookie word0 = `0x00000001C1F8DB40` (byte order previously reversed).
- RPM/SPMI ready bit is **bit0=1** (`0x0c16f0b4` polled with `TBZ W0,#0`).
- HLE PBL now loads the **decrypted LinuxLoader PE32**
  (`q1_16476800119700000_linuxloader.pe`, 630,784 B) at its linked VA
  `0x9FA000B8` (PE sections copied from host file; the `_elf64.bin` / `_fv.bin`
  ABL images are encrypted blobs starting `04 00 00 19 c4 ...`, not executable).
- HLE PBL handoff: XBL's fatal-reset path `0x14026cb8` is patched with
  `B 0x14020498` (note: AArch64 `B` target = address of branch + imm26<<2,
  NOT PC+4); `0x14020498` holds a 5-instruction trampoline setting
  `X27=0x9FFF0000` and branching to `X16=0x9FA30250`
  (`Qcom_FastbootInitialize`, the ABL fastboot entry).
- **Verified with `-d int,cpu`**:
  XBL entry `0x14020290` -> `0x14016000` -> `sbl1_main` -> `0x14026cb8` ->
  handoff -> **ABL PE executes at 10 distinct PCs**:
  `0x9FA30250`, `0x9FA013EC`, `0x9FA01C2C`, `0x9FA013F8`, `0x9FA01400`,
  `0x9FA01410`, `0x9FA30270`, `0x9FA30274`, `0x9FA35C24`, `0x9FA30290`.
- Remaining gap: ABL stalls at `0x9FA30290` (`STR X28,[X21,#-8]!` with
  `X21=0`) because jumping directly into `Qcom_FastbootInitialize` skips EDK2
  SEC/DXE core init (uninitialized globals).  Full fastboot requires either
  emulating EDK2 DXE init or supplying the decrypted ABL FV + its handoff.
