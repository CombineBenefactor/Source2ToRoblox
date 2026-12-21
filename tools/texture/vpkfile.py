"""Extracts one file from a Source 2 VPK (read-only) and prints its readable strings. Usage: vpkfile.py <vpk> <path>"""
import os, re, struct, sys

def find(path, want):
    with open(path, 'rb') as f:
        sig, ver, tree = struct.unpack('<III', f.read(12))
        header = 28 if ver == 2 else 12
        f.seek(header)
        data = f.read(tree)
    p = 0
    def s():
        nonlocal p
        e = data.index(b'\0', p); r = data[p:e].decode('utf-8', 'replace'); p = e + 1; return r
    while True:
        ext = s()
        if not ext: break
        while True:
            d = s()
            if not d: break
            while True:
                n = s()
                if not n: break
                crc, preload, arch, off, length = struct.unpack_from('<IHHII', data, p)
                pre = data[p + 18:p + 18 + preload]
                p += 18 + preload
                full = (d.strip() + '/' if d.strip() else '') + n + '.' + ext
                if full == want:
                    if arch == 0x7FFF:
                        with open(path, 'rb') as f:
                            f.seek(header + tree + off)
                            return pre + f.read(length)
                    arc = path.replace('_dir.vpk', '_%03d.vpk' % arch)
                    with open(arc, 'rb') as f:
                        f.seek(off)
                        return pre + f.read(length)
    return None

blob = find(sys.argv[1], sys.argv[2])
if blob is None:
    sys.exit('not found')
for m in re.finditer(rb'[\x20-\x7e]{6,}', blob):
    print(m.group().decode())
