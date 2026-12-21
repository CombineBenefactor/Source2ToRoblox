"""Checks rendered test plates against their source UV mappings (dev)."""
import math, sys
import numpy as np
from PIL import Image
QUAD = {(0, 0): 'R', (1, 0): 'G', (0, 1): 'B', (1, 1): 'Y'}
def classify(rgb):
    r, g, b = [int(c) for c in rgb]
    if r > 150 and g > 150 and b < 110: return 'Y'
    if r > 150 and g < 90 and b < 90: return 'R'
    if g > 150 and r < 110 and b < 110: return 'G'
    if b > 150 and r < 110 and g < 110: return 'B'
    return None
im = np.asarray(Image.open(sys.argv[1]).convert('RGB'))
H, W = im.shape[:2]
pos = np.array([12.0, 30.0, 50.01]); look = np.array([12.0, 5.0, 50.0])
f = look - pos; f /= np.linalg.norm(f)
r = np.cross(f, [0, 1, 0]); r /= np.linalg.norm(r); u = np.cross(r, f)
tanY = math.tan(math.radians(35)); tanX = tanY * W / H
plates = {  # name: centre, gu, gv, u0, v0
    'rotated 30':        ((0, 50),  (-0.216506, -0.125),  (0.125, -0.216506),  0.1, 0.3),
    'mirrored + rot 60': ((12, 50), (-0.125, -0.216506),  (-0.216506, 0.125),  0.2, 0.7),
    'uneven + rot 90':   ((24, 50), (0.0, -0.25),         (-0.125, 0.0),       0.0, 0.0),
}
counts = {k: [0, 0] for k in plates}
for py in range(0, H, 2):
    for px in range(0, W, 2):
        nx = (px + 0.5) / W * 2 - 1; ny = 1 - (py + 0.5) / H * 2
        d = f + r * nx * tanX + u * ny * tanY
        k = (5.2 - pos[1]) / d[1]
        hx, hz = pos[0] + d[0] * k, pos[2] + d[2] * k
        for name, ((cx, cz), gu, gv, u0, v0) in plates.items():
            dx, dz = hx - cx, hz - cz
            if abs(dx) > 3.7 or abs(dz) > 3.7: continue
            c = classify(im[py, px])
            if not c: continue
            uu = u0 + gu[0] * dx + gu[1] * dz; vv = v0 + gv[0] * dx + gv[1] * dz
            counts[name][1] += 1
            counts[name][0] += QUAD[(int(uu % 1 >= 0.5), int(vv % 1 >= 0.5))] == c
for name, (ok, n) in counts.items():
    print(f'{name:18} {ok}/{n} pixels match the source mapping ({ok / max(1, n):.1%})')
