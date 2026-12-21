"""Fits how Texture.UVScale combines with Rotation (dev)."""
import math, sys
import numpy as np
from PIL import Image
im = np.asarray(Image.open(sys.argv[1]).convert('RGB')).astype(int)
H, W = im.shape[:2]
pos = np.array([30.0, 32.0, 75.01]); look = np.array([30.0, 5.0, 75.0])
f = look - pos; f /= np.linalg.norm(f)
r = np.cross(f, [0, 1, 0]); r /= np.linalg.norm(r); u = np.cross(r, f)
tanY = math.tan(math.radians(35)); tanX = tanY * W / H
def cls(p):
    R, G, B = p
    if R > 150 and G > 150 and B < 110: return 3
    if R > 150 and G < 90 and B < 90: return 0
    if G > 150 and R < 110 and B < 110: return 1
    if B > 150 and R < 110 and G < 110: return 2
    return -1
QUAD = {(0, 0): 0, (1, 0): 1, (0, 1): 2, (1, 1): 3}
for cx, label in ((20, 'UVScale (1, 2)'), (40, 'UVScale (1, 0.5)')):
    S_given = (1, 2) if cx == 20 else (1, 0.5)
    pts = []
    for py in range(0, H, 3):
        for px in range(0, W, 3):
            nx = (px + 0.5) / W * 2 - 1; ny = 1 - (py + 0.5) / H * 2
            d = f + r * nx * tanX + u * ny * tanY
            k = (5.2 - pos[1]) / d[1]
            hx, hz = pos[0] + d[0] * k, pos[2] + d[2] * k
            if abs(hx - cx) > 7.6 or abs(hz - 75) > 7.6: continue
            c = cls(im[py, px])
            if c >= 0: pts.append((cx + 8 - hx - 8, 75 + 8 - hz - 8, c))
    P = np.array(pts)
    th = math.radians(30)
    best = []
    for name, S in (('multiply', S_given), ('divide', (1 / S_given[0], 1 / S_given[1])), ('ignored', (1, 1))):
        for order in ('after', 'before'):
            q0 = P[:, 0] / 8; q1 = P[:, 1] / 8
            if order == 'before': q0, q1 = q0 * S[0], q1 * S[1]
            a = -th
            r0 = math.cos(a) * q0 - math.sin(a) * q1; r1 = math.sin(a) * q0 + math.cos(a) * q1
            if order == 'after': r0, r1 = r0 * S[0], r1 * S[1]
            bestc = (0, 0, 0)
            for cu in np.arange(0, 1, 0.01):
                iu = ((r0 + cu) % 1 >= 0.5).astype(int)
                for cv in np.arange(0, 1, 0.01):
                    iv = ((r1 + cv) % 1 >= 0.5).astype(int)
                    pred = iu + 2 * iv  # (0,0)->0 R, (1,0)->1 G, (0,1)->2 B, (1,1)->3 Y
                    ok = np.mean(pred == P[:, 2])
                    if ok > bestc[0]: bestc = (ok, cu, cv)
            best.append((bestc[0], name, order, bestc[1], bestc[2]))
    best.sort(reverse=True)
    print(label, len(P), 'px:', '; '.join(f'{n} {o}: {v:.3f} (c={cu:.2f},{cv:.2f})' for v, n, o, cu, cv in best))
