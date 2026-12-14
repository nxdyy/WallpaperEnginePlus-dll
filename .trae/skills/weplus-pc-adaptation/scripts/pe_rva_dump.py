"""Dump or scan bytes from a PE file by RVA/VA.

Usage:
  python pe_rva_dump.py <exe> <rva|va>:<length> [...]
  python pe_rva_dump.py <exe> --scan <hexpattern> [--mask <hexmask>]

Accepts both RVA and VA (>= 0x140000000) for dump addresses.
Prints section table, then hex rows with RVA prefixes.
"""

import struct
import sys


def load_sections(path):
    with open(path, "rb") as f:
        data = f.read()

    pe = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[pe:pe + 4] == b"PE\0\0", "not a PE file"
    coff = pe + 4
    num_sections = struct.unpack_from("<H", data, coff + 2)[0]
    opt_size = struct.unpack_from("<H", data, coff + 16)[0]
    opt = coff + 20
    image_base = struct.unpack_from("<Q", data, opt + 24)[0]
    section_table = opt + opt_size

    sections = []
    for i in range(num_sections):
        off = section_table + i * 40
        name = data[off:off + 8].rstrip(b"\0").decode("ascii", "replace")
        vsize, va, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append((name, va, vsize, raw_ptr, raw_size))
    return data, image_base, sections


def rva_to_off(sections, rva):
    for _name, va, vsize, raw_ptr, raw_size in sections:
        if va <= rva < va + max(vsize, raw_size):
            return raw_ptr + (rva - va)
    return None


def off_to_rva(sections, off):
    for _name, va, vsize, raw_ptr, raw_size in sections:
        if raw_ptr <= off < raw_ptr + raw_size:
            return va + (off - raw_ptr)
    return None


def dump(data, sections, rva, length):
    off = rva_to_off(sections, rva)
    if off is None:
        print("0x%X: unmapped" % rva)
        return
    chunk = data[off:off + length]
    for i in range(0, len(chunk), 16):
        row = chunk[i:i + 16]
        hexpart = " ".join("%02X" % b for b in row)
        print("0x%X: %-47s" % (rva + i, hexpart))


def scan(data, sections, pattern, mask=None):
    hits = []
    pos = 0
    while True:
        pos = data.find(pattern, pos)
        if pos < 0:
            break
        if mask and not all((data[pos + i] & mask[i]) == (pattern[i] & mask[i])
                            for i in range(len(pattern))):
            pos += 1
            continue
        rva = off_to_rva(sections, pos)
        if rva is not None:
            hits.append(rva)
        pos += 1
    print("pattern=%s count=%d" % (pattern.hex().upper(), len(hits)))
    for hit in hits:
        print("  0x%X" % hit)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1

    data, image_base, sections = load_sections(sys.argv[1])
    print("image_base=0x%X" % image_base)
    for name, va, vsize, raw_ptr, raw_size in sections:
        print("%-8s va=0x%08X vsize=0x%X raw=0x%X size=0x%X" %
              (name, va, vsize, raw_ptr, raw_size))

    args = sys.argv[2:]
    if args[0] == "--scan":
        pattern = bytes.fromhex(args[1])
        mask = bytes.fromhex(args[3]) if len(args) > 3 and args[2] == "--mask" else None
        scan(data, sections, pattern, mask)
        return 0

    for arg in args:
        if ":" not in arg:
            print("invalid argument: %s" % arg)
            return 1
        addr_s, len_s = arg.split(":")
        addr = int(addr_s, 0)
        if addr >= image_base:
            addr -= image_base
        dump(data, sections, addr, int(len_s, 0))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
