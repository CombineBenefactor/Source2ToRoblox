"""Fits the wedge Right-face texture mapping with true back-projection (dev)."""
import math, sys
import numpy as np
from PIL import Image
sys.path.insert(0, r'D:\Source2ToRoblox\tools\gore')

QUAD = {(0, 0): 'R', (1, 0): 'G', (0, 1): 'B', (1, 1): 'Y'}
def classify(rgb):
    r, g, b = [int(c) for c in rgb]
    if r > 120 and g > 120 and b < 90: return 'Y'
    if r > 120 and g < 70 and b < 70: return 'R'
    if g > 120 and r < 90 and b < 90: return 'G'
    if b > 150 and r < 60 and g < 60: return 'B'
    return None

im = np.asarray(Image.open(sys.argv[1]).convert('RGB'))
H, W = im.shape[:2]
pos = np.array([2.0, 6.0, 14.0]); f = np.array([-1.0, 0, 0]); r = np.array([0, 0, -1.0]); u = np.array([0, 1.0, 0])
tanY = math.tan(math.radians(35)); tanX = tanY * W / H
faceX = -14 + 0.2
samples = []
for py in range(0, 535, 2):
    for px in range(0, W, 2):
        nx = (px + 0.5) / W * 2 - 1; ny = 1 - (py + 0.5) / H * 2
        d = f + r * nx * tanX + u * ny * tanY
        k = (faceX - pos[0]) / d[0]
        hit = pos + d * k
        ly, lz = hit[1] - 6, hit[2] - 14
        if abs(ly) > 3.8 or abs(lz) > 3.8 or ly > lz - 0.3: continue   # inside the triangle, away from edges
        c = classify(im[py, px])
        if c: samples.append((ly, lz, c))

def predict(s, t, sign, rot=45, S=4.0):
    cu = cv = 4 / S
    a = math.radians(rot) * sign
    du, dv = s / S - cu, t / S - cv
    uu = cu + du * math.cos(a) - dv * math.sin(a)
    vv = cv + du * math.sin(a) + dv * math.cos(a)
    return QUAD[(int((uu % 1) >= 0.5), int((vv % 1) >= 0.5))]

axes = {'U=-Z,V=-Y (origin +Y+Z)': lambda ly, lz: (4 - lz, 4 - ly), 'U=+Z,V=-Y': lambda ly, lz: (4 + lz, 4 - ly),
        'U=-Z,V=+Y': lambda ly, lz: (4 - lz, 4 + ly), 'U=+Z,V=+Y': lambda ly, lz: (4 + lz, 4 + ly),
        'U=-Y,V=-Z': lambda ly, lz: (4 - ly, 4 - lz), 'U=+Y,V=-Z': lambda ly, lz: (4 + ly, 4 - lz),
        'U=-Y,V=+Z': lambda ly, lz: (4 - ly, 4 + lz), 'U=+Y,V=+Z': lambda ly, lz: (4 + ly, 4 + lz)}
res = []
for name, fn in axes.items():
    for sign in (1, -1):
        ok = sum(predict(*fn(ly, lz), sign) == c for ly, lz, c in samples)
        res.append((ok / max(1, len(samples)), name, sign))
res.sort(reverse=True)
print(len(samples), 'samples;', '; '.join(f'{n} sign {s:+d}: {v:.2f}' for v, n, s in res[:4]))
