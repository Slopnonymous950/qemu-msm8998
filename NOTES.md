# Technical notes — MSM8998 HLE PBL / XBL / ABL

## XBL image layout

- `xbl.img` is an unencrypted ELF64 AArch64 executable, `e_entry = 0x14020290`,
  16 program headers (14 PT_LOAD), no section headers.
- `0x14020290` is the ARM64 vector table: `B 0x14020298; B 0x14016000` — the
  reset handler is `0x14016000` in IMEM (`PH3`, VA `0x14015000..0x14065150`).
- `PH0` (0x3c0 B) is a Qualcomm MBNv5/ELF hash header mirroring the PT_LOADs.
- XBL's built-in MMIO device table (file offset `0xb3f00..0xb4f00`):

| Device | Base | Size |
|---|---|---|
| BOOT_CONFIG / QFPROM | `0x00070000` | `0x00010000` |
| GCC CLK CTL | `0x00100000` | `0x000B0000` |
| RPM MSG RAM | `0x00778000` | `0x00008000` |
| SECURITY CONTROL | `0x00780000` | `0x00007000` |
| PRNG_CFG_PRNG | `0x00790000` | `0x00010000` |
| UFS REGS | `0x01DA0000` | `0x00020000` |
| CRYPTO0 | `0x01DC0000` | `0x00040000` |
| TLMM CSR | `0x03400000` | `0x00C00000` |
| PMIC ARB SPMI | `0x08000000` | `0x02800000` |
| USB30_PRIM | `0x0A800000` | `0x0011B000` |
| APCS_CC | `0x17800000` | `0x00100000` |
| QTIMER | `0x17900000` | `0x00030000` |
| APCS_GIC500_GICD / GICR | `0x17A00000` / `0x17B00000` | `0x10000` / `0x100000` |
| IMEM Cookie Base | `0x146BF000` | `0x00001000` |
| Log Buffer / Info Blk | `0x9FFF7000` / `0x9FFFF000` | `0x8000` / `0x1000` |

## HLE MMIO values found by tracing XBL

- GCC window `0x00100000..0x001B0000` → `0` (busy/ACK bit clear so start/wait
  loops complete).
- PRNG `0x00790000..0x007A0000` → `0x02000001` (bit25 ready, bit0 data ready).
- BOOT_CONFIG `0x00070000+0x28` → `0x000620E1` (HWID).
- IMEM cookie `0x146BF000`: DDI magic in **low 32 bits** = `0x00000001C1F8DB40`
  (`W8 == 0xC1F8DB40` check in `ddi_cookie_init_magic` at `0x1402C4B8`).
- RPM/SPMI `0x0C16F0B4` ready bit is **bit0=1** (`TBZ W0,#0` poll in
  `sub_14054128` / `sub_14053F20`).
- QTIMER returns `qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) & 0xFFFFFFFF`.

## ROM blob patching (important)

`load_elf()` registers each ELF segment as a QEMU ROM blob applied by
`rom_reset` at VM start. Any `cpu_physical_memory_write()` /
`address_space_write()` done during machine init or CPU reset to a ROM-backed
address is overwritten. To patch XBL code/data, use `rom_ptr(addr, len)` after
`load_elf()` and modify the returned host pointer directly. `rom_ptr()` returns
NULL for BSS / non-file-backed addresses (e.g. `0x146BF000`); those must be
initialised at CPU reset via `cpu_physical_memory_write()`.

AArch64 `B` target = **address of the branch instruction** + `sign_extend(imm26 << 2)`
(not PC+4).

## Key XBL functions (IDA names/types applied)

- `sbl1_main(0x14020FB0)`: receives `pbl_cookie = x0 = 0x146BF000`; copies
  `0xA8` bytes to `0x1407F290`; reads `*(cookie+24)`, `*(cookie+32)`,
  `*(cookie+80)`.
- `ddi_cookie_init_magic(0x1402C4B8)`, `ddi_cookie_copy(0x1402C470)`,
  `memcpy8(0x14025C70)`, `memset8(0x14025CA8)`,
  `memcpy_generic(0x14054344)`, `memcpy_bounded(0x14054684)`,
  `prng_init(0x14035E54)`, `prng_read_words(0x14035EDC)`,
  `pmic_init(0x140271F8)`, `sub_146AE000` (PBL SMC service wrapper).
- PBL SMC IDs observed: `0x82000114/115/116/117/119`, `0x82000210..213`,
  `0x82000310`, `0x82000312`. HLE sync vector at `0x14020490` currently returns
  `X0=0; ERET`.

## ABL PE layout and handoff

- Encrypted ABL images (`*_elf64.bin`, `*_fv.bin`) begin with Qualcomm blob
  header `04 00 00 19 c4 ...` and are not directly executable.
- The decrypted LinuxLoader PE32 (`MZ`) loads at `0x9FA000B8`
  (`IDA_addr = 0x9FA000B8 + PE_offset`). PE entry RVA `0x1000` →
  `0x9FA010B8` (`_ModuleEntryPoint`, standard EDK2 signature
  `(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)`).
- Constructor chain `sub_9FA01160` → `sub_9FA26BC0`:
  - `gImageHandle = X0` (`qword_9FA8F720`)
  - `gST = X1` (`off_9FA8F728`)
  - `gBS = *(X1 + 96)` (`off_9FA8F730`)
  - `gRT = *(X1 + 88)` (`off_9FA8F738`)
- `UefiBootServicesTableLib.c:7` asserts `gImageHandle/gST/gBS != NULL`.
- HLE PBL supplies a minimal EFI_SYSTEM_TABLE at `0x9FFF8000` with
  `+8 = 0xFFFFFFFF`, `+88 = 0x9FFF8A00`, `+96 = 0x9FFF8B00`, sets
  `X0 = 0x9FA000B8`, `X1 = 0x9FFF8000`, `X27 = 0x9FFF0000`, `SP_EL3 = 0x9FFF0000`,
  and branches to `0x9FA010B8` from a trampoline at `0x14020498` patched into
  XBL's fatal-reset path `0x14026cb8`.
- `Qcom_FastbootInitialize` (fastboot dispatcher) is at `0x9FA30250`;
  `Qcom_QueueUsbReceive` (CVE-2021-1931 site) calls
  `UsbDeviceProtocol->Send(1, 0x1000000, gRxBuffer)` at `0x9FA2E7D0`, with
  `gRxBuffer = qword_9FA8F780` (1 MiB) allocated by
  `Qcom_FastbootUsbDeviceStart` (`0x9FA2E7E4`).

## Current state

XBL executes into `sbl1_main`, hands off to ABL, and 86 distinct ABL PCs
execute (EDK2 constructors / init) with zero ABL Data Aborts. HLE PBL supplies
a minimal `EFI_SYSTEM_TABLE` at `0x9FFF8000` with `+8=0xFFFFFFFF`,
`+88=gRT`, `+96=gBS`, `+0x68=1` (NumberOfTableEntries),
`+0x70=0x9FFF8100` (ConfigurationTable with VendorGuid
`bc980032dbdf502485193fd307f1854a` and VendorTable `0x9FFF8200`
containing a minimal `EFI_HOB_HANDOFF_INFO_TABLE`).

HLE PBL additionally supplies stub `EFI_BOOT_SERVICES` (`0x9FFF8B00`) and
`EFI_RUNTIME_SERVICES` (`0x9FFF8A00`) tables, a `GetVariable` stub returning
`EFI_NOT_FOUND` (`0x9FFF9000`), and bypasses ABL's stack-canary checks that
fail under the minimal EFI handoff.

With these, `sub_9FA26F88` finds the GUID (no longer `EFI_NOT_FOUND`) and
**469 distinct ABL PCs execute** (EDK2 DXE init, timer/PCD/config-table
constructors) with zero ABL Data Aborts. ABL's `LocateProtocol` timer probe (`sub_9FA35F80`) now returns
`EFI_NOT_FOUND` cleanly, and `DxeHobLib` discovers the HOB list
(`qword_9FA8F758 = 0x9FFF8200`) via the second ConfigurationTable entry
(GUID `a97eb19b9ccf59b0f698cf4afa26d244`). ABL currently hits an
`ASSERT(FALSE)` at `HobLib.c:130` because the minimal HOB handoff table is
incomplete (missing Memory/CPU HOBs and full header fields). Reaching
fastboot needs a faithful HOB list + PCD database, real protocol
implementations (the uniform zeroed interface returned by HLE
`LocateProtocol` causes `CompareMem(NULL, ...)` at `0x9FA053DC`), and the
`USB30_PRIM` TCP gadget. HLE now includes a working page-bump allocator
at `gBS+0x40` backed by DDR `0xA0000000`. HLE now provides a `LocateProtocol` stub returning a valid
interface pointer, full `EFI_HOB_HANDOFF_INFO_TABLE` fields, an
`EFI_HOB_GUID_TYPE` HOB, and `CpuDeadLoop` bypasses.

## PBL SMC hook and XBL rename/typing (track C)

`target/arm/helper.c` now calls `arm_register_smc_hook()` from
`arm_cpu_do_interrupt_aarch64()` on `EXCP_SMC`; `hw/arm/msm8998.c` implements
`msm8998_smc_hook()` (logs SMC id/args, advances PC by 4, returns X0=0).
Machine property `-M msm8998,pbl-handoff=on` disables the fatal-reset ABL
trampoline so XBL's genuine SBL1-to-ABL load path can be exercised.

Only 4 SMCs observed before XBL's first fatal: `0x82000310`
(`PblGetFeatureFlag` via `sub_1402D898`, X2=0x14082B98). Fixing the HLE PBL
cookie pointer at `0x146BF018` (flash dev info), `0x146BF020` (flash type),
`0x146BF050` (boot info) in `msm8998_cpu_reset` moved the genuine path past
`sbl1_mc.c:1395` to `boot_pbl_v2.c:1030` (`BootClearPageTableRange` with
TTBR0=0 from `BootMapMemoryTable` returning 1).

IDA names/types applied to `/workspace/research/quest1_tz/xbl.img.i64`:
`PblSmcCall (0x146AE000)`, `Sbl1InitMemoryMap (0x14020C08)`,
`BootMapMemoryRange (0x140265F8)`, `BootLookupPageTableEntry (0x14026780)`,
`BootClearPageTableRange (0x14026820)`, `BootMapPageTableEntry (0x14026318)`,
`BootMapMemoryTable (0x14025FE8)`, `PblGetFeatureFlag (0x1402D898)`,
`PblFlashInit (0x1402CB30)`, `PblGetFlashInfo (0x1402D250)`,
`PblCheckXpuViolation (0x14027268)`, `Sbl1FatalReset (0x14022390)`,
`PblAuthMetadata (0x1402DA80)`, `PblAuthSegmentHashCheck (0x1402DB30)`,
`PblAuthHashSegment (0x1402DBA8)`, `PblAuthReadByte (0x1402DBDC)`,
`Sbl1DdrSetParams (0x14021510)`, `Sbl1FatalError (0x14026B60)`,
`BootInitInterfaces (0x1402DE78)`, `BootGetTtbr0 (0x14016BD0)`,
`BootGetCookiePtr (0x14020FA0)`, `BootDloadDumpCheck (0x1402D158)`.

### Genuine PBL handoff progress (`pbl-handoff=on`)

- HLE PBL now initialises `TTBR0_EL3 = 0x85E00000` with four 1 GiB block
  descriptors (`0x401`, `0x40000401`, `0x80000401`, `0xC0000000401`), MAIR/TCR,
  expands XBL's L2/L3 pool counters at `0x140701A0` to 64/256 pages at
  `0x85E10000`/`0x85F00000`, and sets PBL cookie flash/boot pointers
  `0x146BF018/48 = 0x146BF400`, `0x146BF020 = 2`, `0x146BF050 = 0x146BF500`,
  `*(0x146BF400) = 4` (UFS/SDCC slot expected by `sub_140269B8`).
- `msm8998_smc_hook()` now writes X1..X3 into `*X7` (`out_fields`) exactly as
  `PblSmcCall` does, with `0x82000119` returning `*out = 1` (flash ready), and
  does **not** advance `env->pc` (already past SMC on exception entry).
- Genuine path advanced through these fatal checkpoints:
  `sbl1_mc.c:1395` → `boot_pbl_v2.c:1030` → `boot_page_table.c:446` →
  `boot_pbl_v2.c:165` → `boot_flash_dev_if.c:42` → `boot_elf_loader.c:1340`.
- Current blocker: `sub_14029D90` polls SDCC controller MMIO for hotplug slot 1
  (`v4=1, v3=1` for flash type 4); HLE MMIO returns 0 so it returns 0xFFFF and
  `sub_1402BA40` gets a NULL ELF-header buffer. Next: emulate SDCC/UFS MMIO
  ready/status + flash read backing store (from the ABL image) so XBL's
  `boot_elf_loader.c` loads ABL and performs its native handoff.

- Regression fix: SMC hook registration and PBL cookie writes are gated on
  `pbl-handoff=on`; default `fastboot-harness=off/on` restore 455/187 distinct
  ABL PCs. `pbl-handoff=on` still reaches `boot_elf_loader.c:1340`, where
  `sub_14029D90` needs the CDT (config data table) populated from PBL flash
  (`unk_140835C0` / `dword_140835B0`) before SDCC hotplug slot 1 can be found.

### CDT / flash backing findings

- HTTP range requests on v50 OTA `q1_49845030443200410.zip` (`payload.bin`
  stored at zip offset 1148, `CrAU` v2 manifest 75,230 B at +24) show the
  partition list: `abl, boot, cmnlib, cmnlib64, devcfg, hyp, keymaster,
  modem, ovrtz, pmic, rpm, system, tz, xbl`. **No `cdt` partition exists in
  the OTA** — the SDCC/CDT hotplug data is factory-programmed per device.
- `xbl.img` does contain XBL's built-in config database (`0x0D00CAFE` magic)
  at VA `0x14071F98..0x140720C0`; `sub_1403C008` / `sub_1403D4B0` populate
  `unk_140835C0` with 6 config-source entries (`/dev/v/sdc1..c4`, `/dev/v/fs1`,
  `/dev/v/dll.ull`) but none carries the SDCC hotplug slot type 3..5.
- `pbl-handoff=on` HLE stub at `sub_14029D90` returns SDCC slot 1 directly.
  XBL then advances past `boot_elf_loader.c:1340` to
  `boot_flash_target.c:1352` (`sub_1402B618` ELF-header read, status
  `0x1000034`), where the real PBL flash image backend is needed.
- The genuine flash ABL ELF image is `abl_16476800119700000.img` (274,432 B,
  ELF32 ARM64 header, entry `0x9FA00000`, matching our decrypted PE version).

### ABL flash image backing (WIP)

`-M msm8998,pbl-handoff=on,abl-flash=<abl ELF image>` loads the real ABL ELF
flash image at guest `0x85F80000` and constructs a synthetic flash descriptor
chain (`0x146BF600`..`0x146BF760`) with a 4096-byte block-copy read shim so
XBL's `sub_1402A000`/`sub_1403C4D4` can read ABL flash blocks. Currently
`sub_1403C258` still rejects the synthetic descriptor; a real factory `cdt`
dump is needed to populate the exact config node structure.

### Factory CDT dump + ELF flash read progress

- `cdt.img` from rooted Android (4096 B) is **all zeros** (SHA256
  `ad7facb2...`); `gpt.img` failed because Quest 1 uses UFS `/dev/block/sda`,
  not `/dev/block/mmcblk0`. No factory CDT data is available from this dump.
- Genuine path now installs a synthetic flash descriptor chain + IMEM code
  trampoline (`0x1403F800` setup, `0x1403C1E8` block-copy read shim,
  `0x1403C258` no-op auth callback, `0x1402A000` hook) that re-arms all 16
  hotplug slots before every flash read. `-M msm8998,abl-flash=<file>` loads
  the real ABL ELF image into guest DDR `0x85F80000`.
- XBL's `boot_elf_loader.c` now reads the 64-byte ELF header from the ABL
  flash image, calls PBL auth SMCs `0x82000212`, `0x82000210`, `0x82000211`
  (all return 0), and reaches `boot_elf_loader.c:545` error `0x72` in
  `sub_1403D1E0` (config-table refcount exhausted by the synthetic CDT).

- HLE `UsbDeviceProtocol->Send(endpoint, len, buf)` (slot +0x10, stub at
  0x9FFF9600) now streams bulk-IN bytes to the USB30_PRIM TCP gadget MMIO
  0x0A800008, ready for ABL's fastboot responder. `scripts/fb_tcp.py` is
  the host client.
- UFS GPTs (`gpt0.img`..`gpt5.img`) parsed: LUN3 holds `cdt` (512 B, zero)
  and `ddr` (128 KiB, type 9cc1a0206a28fa429ce7f64c3226a794). `ddr.img`
  has not been dumped yet; it is the remaining candidate for PBL's config DB.

### HLE EFI / fastboot harness progress (track 2)

- Dedicated ABL stack: handoff trampoline sets `SP_EL3 = 0x9FFF7000` (32 KiB,
  separate from XBL's 12 KiB stack) and saves X30 at `0x9FFF7FF0`;
  `Qcom_FastbootInitialize` epilogue restores X30 from that slot.
- `fastboot-harness=on` now enters `Qcom_FastbootUsbDeviceStart` (`0x9FA2E960`)
  — the real fastboot entry that calls `Qcom_FastbootInitialize` and then
  `while(1) Qcom_QueueUsbReceive()`.
- HLE additions: `GetMemoryMap` reports `*Size=0x30` (one descriptor),
  callable vtable slots at `0x9FFF0000`/`0x9FFFA000`, HLE BoardInfo protocol
  (`sub_9FA0A2DC`), no-op internal pool-free (`sub_9FA04E48`), assert guard
  `sub_9FA210A4` sets Z=1, `dword_9FA7E3D0 = 3` platform type,
  `UsbDeviceProtocol->Send` wired to USB30_PRIM TCP gadget.
- Progress: default path 455 -> 569 distinct ABL PCs; harness path 187 -> 505
  distinct ABL PCs (peak 667 / 4 exceptions at one checkpoint).
- Current blocker: `Qcom_DeviceInfoInit` / `sub_9FA1C148` Data Abort on
  board-info flags sourced from XBL's platform/HOB handoff; fixes to the
  remaining EFI variable/board-info protocol state are needed to enter the
  `Qcom_QueueUsbReceive` command loop and verify `getvar:unlocked`.

### PE base relocation fix

- ABL PE32+ (`q1_16476800119700000_linuxloader.pe`) has `ImageBase = 0` and
  thousands of `IMAGE_REL_BASED_DIR64` entries in `.reloc`; QEMU now biases
  every DIR64 slot by the load base `0x9FA000B8` right after section load.
  Without this, internal pointer tables (GUIDs, strings, protocol lists) hold
  unrelocated RVAs.
- Remaining blocker to `Qcom_QueueUsbReceive`: `Qcom_DeviceInfoInit`
  (`sub_9FA1C148`/`sub_9FA1C268`) Data Abort reading board-info flags from
  PBL's runtime-synthesized platform data (no partition contains the CDT).

### Critical PE load-base / IDA bias discovery

- IDA's ABL DB (`abl_16476800119700000_elf64.bin.i64`) was built from the ELF64
  wrapper which places `MZ` 0xB8 bytes into the loaded segment, so **IDA address
  = runtime address + 0xB8**. The decrypted PE itself is linked for
  **`0x9FA00000`**, not `0x9FA000B8`.
- Loading at `0x9FA000B8` shifted all PC-relative `ADRP+ADD` targets by 0xB8:
  e.g. `Qcom_DeviceInfoInit`'s jump table at runtime `0x9FA60500` (PE offset
  0x60500) was read as ASCII from `0x9FA60448`, causing the Data Abort storm.
- Corrected: PE sections load at `0x9FA00000`, DIR64 relocations biased by
  `0x9FA00000`, entry points `0x9FA01000` (default) / `0x9FA2E8A8` (harness),
  and all IDA-derived HLE patch addresses shifted by `-0xB8`.
- With the corrected base, ABL runs **cleanly with only 4 exceptions** (no
  Data Aborts, no UNDEF storms): 328 distinct ABL PCs default, 331 harness.
  Remaining harness loop is between ABL's internal pool allocator
  (`sub_9FA04D5C`) and `DebugPrint` canary checks; `Qcom_QueueUsbReceive` /
  `getvar:unlocked` still to be reached.

### Canary / pool HLE (corrected runtime addresses)

- ABL sets default stack canary `0xC0C0C0C0` in `_ModuleEntryPoint`
  (IDA `0x9FA016EC`, runtime `0x9FA015F0`). `Qcom_StackGuardChkSetup`
  (runtime `0x9FA08810`) would overwrite it with a value from HLE EFI protocol;
  stubbing StackGuardChkSetup lets all original canary checks pass with
  `0xC0C0C0C0`.
- HLE internal pool allocator (`sub_9FA04D5C` -> `0x9FFF9800` bump stub),
  no-op pool-free (`sub_9FA04D90`), and CpuDeadLoop skip
  (`B 0x9FA08918` at `0x9FA08910`) keep ABL running with 4 exceptions.
- Current harness loop: `Qcom_FastbootInitialize` publishes variables using
  uninitialised partition entries (`dword_9FA8029C`), passing random-size
  values (e.g. `0xdefd2c1e2e0ef000`) to AllocatePoolCopy. Populating ABL's
  BlockIo/GPT partition DB from the dumped UFS GPTs (`gpt0..5.img`) is the
  next step toward `Qcom_QueueUsbReceive`.

### EFI variable services HLE

- `gRT+0x40` (GetNextVariableName), `gRT+0x48` (GetVariable),
  `gRT+0x50` (SetVariable) and `gBS+0x138` now return `EFI_NOT_FOUND` instead
  of `EFI_SUCCESS` with uninitialised `*DataSize`/`*Data`.
- Random-size AllocatePoolCopy calls in `Qcom_FastbootInitialize` persist;
  they originate from ABL's DXE variable/partition publishing state that
  XBL normally populates before the handoff.

### PBL config-DB synthesis blueprint (pbl-handoff=on)

XBL builds its config database from its own `0x0D00CAFE` nodes at
`0x14071F98..0x140720C0` (names `/hdev/sdc2..4`, `BDEV_UFS_DRIVER`,
`BDEV_DEVNULL_DRIVER`) via `sub_1403D4B0` / `sub_1403D538`, filling:
- `byte_14083380` (560 B config-source array, 56 B stride),
- `unk_140835C0` (80 B CDT entries, count `dword_140835B0`),
- `dword_140835B4` (config handle refcount, incremented by `sub_1403C8F0`,
  decremented by `sub_1403C980`; fatal `0x72` via `sub_14027048` if <= 0),
- `dword_14085360` (config DB refcount, decremented by `sub_1403D1E0`).

Our synthetic flash descriptor chain (`FD` at `0x1403FC00`, built by
`0x1403F800` from template `0x1403FA00`) injects an extra `0x0D00CAFE` node
(`CN` at `0x1403FD00`, magic at `+0x28`, vtable `0x1403FD40` with auth
callbacks `0x1403C258` and read shim `0x1403C1E8`) to serve ABL flash reads.
That extra node unbalances XBL's config acquire/release counts.

Tried and reverted: patching the release helpers `sub_1403C980`, `sub_1403D1E0`,
`sub_1402D860`, and `sub_14027048` to no-ops clears `boot_elf_loader.c:545`
but XBL subsequently dereferences an unbalanced config-list node
(Data Abort at `0x14029778`, FAR `0xa0`, or Prefetch Abort storms). Faithful
synthesis requires constructing matching acquire/release config nodes rather
than suppressing the checks. Best verified `pbl-handoff=on` state: 61
exceptions, 1 flash-read shim call (ABL ELF header read + auth SMCs).

#### Refcount init sites (verified, reverted)

- `sub_1403C008` zeroes `dword_140835B4` at `0x1403C01C` (`STR WZR,[X8]`).
- `sub_1403D110` zeroes `dword_14085360` at `0x1403D12C` (`STR WZR,[X8]`).
- Seeding both to `0x1000` at those sites advances `pbl-handoff=on` past
  `boot_elf_loader.c:545` to `boot_sdcc_hotplug.c:552` (`sub_1402D860`), but
  then XBL dereferences an unbalanced config-node callback (`BLR X8` with
  `X8=1` at `0x1402978C`), producing an exception storm. Faithful synthesis
  of the config-node callback linked list is required before these seeds help.
