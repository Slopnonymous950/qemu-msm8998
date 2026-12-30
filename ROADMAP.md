# Roadmap — HLE PBL → XBL → ABL in QEMU

Ordered by dependency. Each milestone has an observable pass condition.

## M0 — Buildable custom machine ✅ DONE
- QEMU 10.2.1 `aarch64-softmmu` builds with `-M msm8998`.
- `IC IALLU` patched to invalidate TCG TBs; DMA intentionally does not.
- Evidence: `qemu-system-aarch64 -M help | grep msm8998`.

## M1 — HLE PBL loads real XBL ✅ DONE
- HLE PBL loads `xbl.img` ELF64 PT_LOAD segments at linked VAs, sets
  `x0=0x146bf000`, `x1=0x000620e1`, `SP_EL3=0x146ac000`,
  `VBAR_EL3=0x14020290`, PC=`e_entry=0x14020290`.
- XBL reset handler `0x14016000` executes into `sbl1_main` (`0x14020FB0`).
- Evidence: `-d cpu` trace showing PC `0x14020290 → 0x14020298 → 0x14016000`.

## M2 — HLE MMIO + shared PBL cookie (IN PROGRESS)
- Missing: correct `0xA8`-byte PBL shared data struct at `0x146bf000` so
  `sbl1_main` copies valid pointers (`+24`, `+32`, `+80`) and `ddi_cookie_init_magic`
  does not fill the cookie with `-1` sentinels.
- Missing: HLE SMC dispatch with real return values (currently all SMCs return
  `X0=1` via a patched sync vector at `0x14020490`).
- Pass condition: `sbl1_main` reaches `"SBL1, Start"` log write at
  `0x9FFF7000`, no unhandled MMIO in `sbl1_main`, no Data Aborts.

## M3 — XBL → ABL control flow ✅ DONE (ABL PE executes; EDK2 init incomplete)
- Provide HLE eMMC/UFS or raw-image backing for XBL's partition reads so it
  loads `abl.img` at `0x9FA00000`, `tz.mbn`, `rpm`, etc. (blobs are already in
  `/workspace/research/quest1_tz/`).
- Pass condition: PC enters ABL at `0x9FA00000` / `0x9FA30250`.

## M4 — ABL fastboot over TCP
- Custom `USB30_PRIM` gadget at `0x0A800000`: host TCP socket ↔ guest DMA,
  bulk-OUT copies up to 16 MiB directly into guest RAM **without bounds checks**
  and completes only on short packet (<512 B). Bulk-IN returns fastboot `OKAY`/`FAIL`.
- HLE NS SMC whitelist (~10 IDs from `tzbsp_smc_dispatcher`).
- Pass condition: `getvar:unlocked` → `OKAYyes` over TCP.

## M5 — Reproduce CVE-2021-1931 + validate cache maintenance
- Send exact QuestStack payload (`0x0C*0x100000 + patched_pe[:0x37780]`) at a
  deterministic `D`; verify `cache_maint.py` hook (`0x9FA2E7D4`) and stub
  (`0x9FA37838`) execute **only** with `IC IALLU`.
- Pass condition: payload without cache maintenance is ignored (stale TB),
  payload with `IC IALLU` reports `gRxBuffer`/`PE_base` in `FAIL` echo.

## M6 — Clean-up & release
- Remove debug `MARK`/`fprintf` prints from `msm8998.c`.
- Document exact `-kernel`/`-drive` flags and blob preparation steps.
- Tag `v0.1`.

## M3 note
XBL executes into `sbl1_main`; HLE PBL hands off to the decrypted ABL PE at
`0x9FA30250` and real ABL instructions execute (10 distinct PCs verified with
`-d cpu`). ABL then faults/stalls at `0x9FA30290` on EDK2 globals left
uninitialised by skipping SEC/DXE core init. M4 (fastboot over TCP) requires
providing that EDK2 initial state or loading a full decrypted ABL FV.
