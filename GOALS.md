# Goals / Definition of Done

1. **Reproducible build**: `git apply patches/*.patch` onto QEMU v10.2.1,
   `./configure --target-list=aarch64-softmmu --enable-debug --disable-docs --disable-tools`,
   `ninja -C build qemu-system-aarch64` succeeds.
2. **HLE PBL → XBL**: `-kernel xbl.img` boots XBL into `sbl1_main` with no
   unhandled MMIO and no Data Aborts.
3. **XBL → ABL**: ✅ HLE PBL hands off to decrypted ABL PE `_ModuleEntryPoint`
   `0x9FA010B8`; 455 distinct ABL PCs verified under `-d cpu`.
4. **EDK2 DXE → fastboot**: ABL passes `EFI_NOT_FOUND` dead loop and reaches
   `Qcom_FastbootInitialize` / command loop; `getvar:unlocked` responds over TCP.
5. **Cache accuracy verified**: DMA-written instructions are stale until the
   guest executes `IC IALLU`.
6. **Self-contained tree**: no hardcoded machine-specific blob paths, no debug
   prints, docs valid standalone.

7. **Genuine SBL1 → ABL handoff (HLE PBL SMCs)**: `-M msm8998,pbl-handoff=on`
   runs XBL's own `sbl1_main` → `Sbl1InitMemoryMap` → flash/ELF loader → ABL
   without the fatal-reset trampoline; XBL constructs the real HOB list and
   transfers to ABL via its native entry path.
