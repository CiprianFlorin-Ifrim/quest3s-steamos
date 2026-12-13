#!/usr/bin/env python3
"""Check that prebuilt vendor modules can load on a self-built kernel (MODVERSIONS).

For every .ko under the given folders, it reads the __versions section (64-byte entries: an 8-byte
CRC and a 56-byte symbol name) and compares each CRC with the kernel's vmlinux.symvers. A symbol that
the kernel does not export must be exported by one of the modules (__ksymtab_strings).

Usage: check_module_crcs.py <vmlinux.symvers> <module_dir> [<module_dir> ...]
Exit 0 when every CRC matches and every symbol resolves, 1 otherwise.
"""
import os
import struct
import sys


def sections(path):
    d = open(path, "rb").read()
    if d[:4] != b"\x7fELF":
        return {}
    shoff, = struct.unpack("<Q", d[0x28:0x30])
    shentsize, shnum, shstrndx = struct.unpack("<HHH", d[0x3a:0x40])
    secs = [struct.unpack("<IIQQQQIIQQ", d[shoff + i * shentsize: shoff + (i + 1) * shentsize]) for i in range(shnum)]
    stro = secs[shstrndx][4]
    out = {}
    for s in secs:
        name = d[stro + s[0]: d.index(b"\0", stro + s[0])].decode()
        out[name] = d[s[4]: s[4] + s[5]]
    return out


def main():
    symvers, dirs = sys.argv[1], sys.argv[2:]
    kernel = {}
    for line in open(symvers):
        parts = line.split("\t")
        if len(parts) >= 3:
            kernel[parts[1]] = int(parts[0], 16) & 0xffffffff
    mods = [os.path.join(dp, f) for d in dirs for dp, _, fs in os.walk(d) for f in fs if f.endswith(".ko")]
    mismatch, exported, needed = {}, set(), {}
    refs = 0
    for m in mods:
        s = sections(m)
        exported |= {x.decode() for x in s.get("__ksymtab_strings", b"").split(b"\0") if x}
        v = s.get("__versions", b"")
        for k in range(0, len(v), 64):
            crc, = struct.unpack("<Q", v[k:k + 8])
            name = v[k + 8:k + 64].split(b"\0")[0].decode()
            refs += 1
            needed.setdefault(name, set()).add(os.path.basename(m))
            if name in kernel and kernel[name] != crc & 0xffffffff:
                mismatch.setdefault(name, set()).add(os.path.basename(m))
    unresolved = sorted(n for n in needed if n not in kernel and n not in exported)
    print(f"modules {len(mods)}, symbol references {refs}, kernel exports {len(kernel)}")
    print(f"CRC mismatches: {len(mismatch)} symbols")
    for n, ms in sorted(mismatch.items())[:30]:
        print(f"  {n}: {len(ms)} modules, e.g. {sorted(ms)[:3]}")
    print(f"unresolved symbols: {len(unresolved)} {unresolved[:20]}")
    sys.exit(0 if not mismatch and not unresolved else 1)


if __name__ == "__main__":
    main()
