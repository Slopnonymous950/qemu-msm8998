# Roadmap

## M0 — Buildable custom machine ✅
`-M msm8998` builds on QEMU 10.2.1; `IC IALLU` patched to invalidate TCG TBs.

## M1 — HLE PBL loads real XBL ✅
`load_elf()` maps XBL PT_LOAD segments at linked VAs; HLE PBL sets
`x0=0x146BF000`, `x1=0x000620E1`, `VBAR_EL3=0x14020290`, `SP_EL3=0x9FFF0000`,
PC=`e_entry=0x14020290`; XBL runs its reset handler `0x14016000` into
`sbl1_main`.

## M2 — HLE MMIO / shared data ✅
Non-overlapping MMIO regions; HLE values derived from XBL's built-in device
table (GCC=0, PRNG=`0x02000001` bit25+bit0 ready, RPM `0x0c16f0b4` bit0=1,
QTIMER=virtual clock). HLE PBL patches XBL ROM blobs in place via `rom_ptr()`
(after `load_elf`, before `rom_reset` copies them); DDI cookie magic is low-32
`0xC1F8DB40` at `0x146BF000`.

## M3 — XBL → ABL control flow ✅
HLE PBL loads the decrypted LinuxLoader PE32 at `0x9FA000B8` via the `abl-pe`
machine property, installs a handoff trampoline on XBL's fatal-reset path
(`0x14026cb8 -> 0x14020498`) that sets `X0=ImageHandle`, `X1=EFI_SYSTEM_TABLE*`,
`X27=stack`, and branches to ABL `_ModuleEntryPoint` `0x9FA010B8`.
Verified 73–105 distinct ABL PCs executing, zero ABL Data Aborts.

## M4 — EDK2 DXE completion → fastboot (IN PROGRESS)
ABL currently reaches `sub_9FA26F88` and dead-loops on `EFI_NOT_FOUND`
(`0x800000000000000E`). Needs a richer HLE EFI_SYSTEM_TABLE: Boot Services
function table, HOB list, PCD database, and TZ SMC responses. Then add the
`USB30_PRIM` TCP gadget (bulk-IN/OUT, 16 MiB non-bounds-checked DMA, short
packet completion) and verify `getvar:unlocked`.

## M5 — Reproduce CVE-2021-1931 + cache validation
Send exact QuestStack payload at deterministic `D`; verify that injected code
without `IC IALLU` is ignored (stale TB) and with `IC IALLU` executes.

## M6 — Cleanup
Remove debug `fprintf` lines, add unit tests for cache helper, tag `v0.1`.
