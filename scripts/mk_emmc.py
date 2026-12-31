#!/usr/bin/env python3
"""Build a synthetic MSM8998 eMMC boot-partition image containing real XBL.

Layout (512-byte LBA), matching real MSM8998 PBL (pbl_flash_sdcc.c):
  LBA 0, 1 : GPT header ("EFI PART" at offset 0, current_lba=1)
  LBA 2    : Qualcomm 512-byte partition table = GPT header copy (first 92 B)
             + 3 x 128-byte entries; entry 0 (offset 128) begins with the
             Qualcomm MBN/ELF hash-header magic and stores the XBL LBA range
             at +0x20/+0x28.
  LBA 8    : XBL ELF64 image (from xbl.img)
"""
import argparse
import struct
import zlib

MAGIC = bytes.fromhex("2cbaa0deddcb0548b4f9f428251c3e98")
SECTOR = 512
IMAGE_SIZE = 16 * 1024 * 1024  # 16 MiB eMMC boot partition
ENTRY_SIZE = 128
NUM_ENTRIES = 4
ENTRY_LBA = 2
XBL_START_LBA = 8


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--xbl", default="/workspace/research/quest1_tz/xbl.img")
    ap.add_argument("--out", default="/workspace/research/quest1_tz/emmc_boot.img")
    args = ap.parse_args()

    xbl = open(args.xbl, "rb").read()
    img = bytearray(IMAGE_SIZE)
    xbl_end_lba = XBL_START_LBA + (len(xbl) + SECTOR - 1) // SECTOR
    last_lba = 8192

    def make_header(entries_crc):
        hdr = bytearray(92)
        hdr[0:8] = b"EFI PART"
        struct.pack_into("<I", hdr, 8, 0x00010000)
        struct.pack_into("<I", hdr, 12, 92)
        struct.pack_into("<Q", hdr, 24, 1)            # current_lba
        struct.pack_into("<Q", hdr, 32, last_lba + 1) # backup_lba
        struct.pack_into("<Q", hdr, 40, 4)            # first_usable_lba (must exceed entry_lba)
        struct.pack_into("<Q", hdr, 48, last_lba)     # last_usable_lba
        hdr[56:72] = bytes(range(0x10, 0x20))         # disk GUID
        struct.pack_into("<Q", hdr, 72, ENTRY_LBA)
        struct.pack_into("<I", hdr, 80, NUM_ENTRIES)
        struct.pack_into("<I", hdr, 84, ENTRY_SIZE)
        struct.pack_into("<I", hdr, 88, entries_crc)
        crc = zlib.crc32(hdr) & 0xFFFFFFFF
        struct.pack_into("<I", hdr, 16, crc)
        return bytes(hdr)

    # LBA 2: 512-byte Qualcomm partition table
    table = bytearray(SECTOR)
    e = memoryview(table)[ENTRY_SIZE:2 * ENTRY_SIZE]
    e[0:16] = MAGIC
    struct.pack_into("<Q", e, 32, XBL_START_LBA)
    struct.pack_into("<Q", e, 40, xbl_end_lba)
    e[0x48:0x60] = b"xbl".ljust(24, b"\0")

    # The 512-byte table contains its own CRC32 at offset 0x58.  Solve the
    # GF(2) fixed point x = CRC32(table whose header has entries_crc = x).
    def crc_with(x):
        t = bytearray(table)
        t[0:92] = make_header(x)
        return zlib.crc32(t) & 0xFFFFFFFF

    c0 = crc_with(0)
    rows = [((crc_with(1 << i) ^ c0) ^ (1 << i), 1 << i) for i in range(32)]
    for bit in range(32):
        piv = next(k for k in range(bit, 32) if (rows[k][0] >> bit) & 1)
        rows[bit], rows[piv] = rows[piv], rows[bit]
        for k in range(32):
            if k != bit and (rows[k][0] >> bit) & 1:
                rows[k] = (rows[k][0] ^ rows[bit][0], rows[k][1] ^ rows[bit][1])
    sol = 0
    for bit in range(32):
        if (c0 >> bit) & 1:
            sol ^= rows[bit][1]
    entries_crc = sol
    assert crc_with(entries_crc) == entries_crc
    hdr = make_header(entries_crc)
    table[0:92] = hdr
    assert zlib.crc32(table) & 0xFFFFFFFF == entries_crc

    img[0:SECTOR] = hdr
    img[SECTOR:2 * SECTOR] = hdr
    img[ENTRY_LBA * SECTOR:ENTRY_LBA * SECTOR + SECTOR] = table
    img[XBL_START_LBA * SECTOR:XBL_START_LBA * SECTOR + len(xbl)] = xbl

    with open(args.out, "wb") as f:
        f.write(img)
    print(f"wrote {args.out}: {len(img)} B, XBL @LBA {XBL_START_LBA}..{xbl_end_lba}, "
          f"hdr_crc={struct.unpack_from('<I', hdr, 16)[0]:08x}, "
          f"table_crc={entries_crc:08x}")


if __name__ == "__main__":
    main()
