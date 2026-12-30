# Goals / Definition of Done

1. **Reproducible build**: `git apply patches/*.patch` onto QEMU v10.2.1,
   `./configure --target-list=aarch64-softmmu --enable-debug --disable-docs --disable-tools`,
   `ninja -C build qemu-system-aarch64` succeeds with zero warnings/errors.
2. **HLE PBL → XBL**: `-kernel xbl.img` boots to `sbl1_main` with no unhandled
   MMIO and no Data Aborts, reaching `"SBL1, Start"` in the log buffer.
3. **XBL → ABL**: ✅ DONE — HLE PBL loads XBL and the decrypted ABL PE, XBL
   executes and hands off to `0x9FA30250`; 10 distinct ABL PCs verified with
   `-d cpu`. (Full EDK2 DXE init still needed for fastboot; see M4.)
4. **ABL fastboot over TCP**: `getvar:unlocked` returns `OKAYyes` via the
   custom `USB30_PRIM` gadget.
5. **Cache accuracy verified**: a DMA-injected instruction sequence is stale
   until the guest executes `IC IALLU`; the `cache_maint.py` hook/stub makes it
   visible.
6. **Clean tree**: no debug `MARK` prints, no blobs committed, README/NOTES/
   ROADMAP accurate to the current state.

## Immediate next goals (this session's follow-ups)
- [ ] Build the proper `0xA8`-byte PBL shared data struct at `0x146bf000`
      from the IDA decompilation of `sbl1_main` and stop `ddi_cookie_init_magic`
      from filling it with `0xffffffff`.
- [ ] Eliminate the `0xc16f0b4` spin in `sbl1_main`.
- [ ] Save IDA database (`xbl.img.i64`) alongside notes for the next agent.
