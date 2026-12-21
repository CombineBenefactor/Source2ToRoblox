"""Lists file paths in a Source 2 VPK directory file (read-only). Usage: vpklist.py <pak01_dir.vpk> <regex>"""
import re, struct, sys

def entries(path):
    with open(path, 'rb') as f:
        sig, ver, tree = struct.unpack('<III', f.read(12))
        assert sig == 0x55AA1234, 'not a VPK'
        f.seek(28 if ver == 2 else 12)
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
                preload = struct.unpack_from('<H', data, p + 4)[0]
                p += 18 + preload
                yield (d.strip() + '/' if d.strip() else '') + n + '.' + ext

rx = re.compile(sys.argv[2], re.I)
for e in entries(sys.argv[1]):
    if rx.search(e): print(e)
