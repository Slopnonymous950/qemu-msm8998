#!/usr/bin/env python3
"""Map a Qcom MBN/ELF64 image's PT_LOAD segments into a flat VA-addressed buffer."""
import struct

def load_elf(path):
    d = open(path, 'rb').read()
    assert d[:4] == b'\x7fELF'
    e_entry, e_phoff = struct.unpack_from('<QQ', d, 24)
    e_phentsize, e_phnum = struct.unpack_from('<HH', d, 54)
    segs = []
    for i in range(e_phnum):
        o = e_phoff + i * e_phentsize
        t, fl, off, va, pa, fsz, msz, al = struct.unpack_from('<IIQQQQQQ', d, o)
        if t == 1:  # PT_LOAD
            segs.append((va, pa, off, fsz, msz, fl))
    return e_entry, segs, d

def read_va(entry, segs, d, va, length):
    for sva, pa, off, fsz, msz, fl in segs:
        if sva <= va < sva + msz:
            delta = va - sva
            out = bytearray()
            for i in range(length):
                a = delta + i
                if a < fsz:
                    out.append(d[off + a])
                else:
                    out.append(0)
            return bytes(out)
    return None

if __name__ == '__main__':
    import sys
    e, segs, d = load_elf(sys.argv[1])
    print(f'entry {e:#x}, {len(segs)} PT_LOAD')
    for sva, pa, off, fsz, msz, fl in segs:
        print(f'  VA {sva:#x}-{sva+msz:#x} off {off:#x} fsz {fsz:#x} flags {fl}')
    if len(sys.argv) > 2:
        va = int(sys.argv[2], 0)
        n = int(sys.argv[3], 0) if len(sys.argv) > 3 else 64
        b = read_va(e, segs, d, va, n)
        print(f'bytes @ {va:#x}:', b.hex() if b else 'UNMAPPED')
        if b:
            open('/tmp/opencode/xbl_dump.bin', 'wb').write(b)
