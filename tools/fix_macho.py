#!/usr/bin/env python3
"""Align __LINKEDIT.vmsize to 16KB (0x4000) and refresh page-0 SHA256 in LC_CODE_SIGNATURE."""
import hashlib, struct, sys

for p in sys.argv[1:]:
    data = bytearray(open(p, "rb").read())
    ncmds = struct.unpack("<I", data[16:20])[0]
    off = 32
    cs_off = cs_sz = 0
    for _ in range(ncmds):
        cmd, sz = struct.unpack("<II", data[off:off+8])
        if cmd == 0x19:
            name = data[off+8:off+24].split(b"\0")[0]
            if name == b"__LINKEDIT":
                vmaddr, vmsz, foff, fsz = struct.unpack("<QQQQ", data[off+24:off+56])
                new_vmsz = (vmsz + 0x3fff) & ~0x3fff
                if new_vmsz != vmsz:
                    struct.pack_into("<Q", data, off+32, new_vmsz)
                    print(f"{p}: __LINKEDIT vmsize {hex(vmsz)} -> {hex(new_vmsz)}")
        elif cmd == 0x1d:
            cs_off, cs_sz = struct.unpack("<II", data[off+8:off+16])
        off += sz
    if cs_off:
        sb = data[cs_off:cs_off+cs_sz]
        cnt = struct.unpack(">I", sb[8:12])[0]
        for i in range(cnt):
            btype, boff = struct.unpack(">II", sb[12+i*8:20+i*8])
            if btype == 0:
                cd = cs_off + boff
                hash_off, ident_off, nspec, ncode, code_lim, hash_sz, hash_type, plat, page_sz_log2 = struct.unpack(">IIIIIBBBB", data[cd+16:cd+40])
                page_sz = 1 << page_sz_log2
                h0 = hashlib.sha256(data[0:page_sz]).digest()
                data[cd+hash_off:cd+hash_off+hash_sz] = h0
    open(p, "wb").write(data)
