"""Fits Roblox Texture UV-transform hypotheses to a top-down screenshot of the quadrant test plates (dev)."""
import math, sys
import numpy as np
from PIL import Image

QUAD = {(0, 0): 'R', (1, 0): 'G', (0, 1): 'B', (1, 1): 'Y'}  # (u half, v half) -> color of the test image


def classify(rgb):
    r, g, b = [int(c) for c in rgb]
    if r > 150 and g > 150 and b < 110: return 'Y'
    if r > 150 and g < 90 and b < 90: return 'R'
    if g > 150 and r < 110 and b < 110: return 'G'
    if b > 150 and r < 110 and g < 110: return 'B'
    return None


def predict(s, t, SU, SV, OU, OV, rot, pivot, sign):
    u0, v0 = (s + OU) / SU, (t + OV) / SV
    if pivot == 'face-center': cu, cv = (4 + OU) / SU, (4 + OV) / SV
    elif pivot == 'face-center-no-offset': cu, cv = 4 / SU, 4 / SV
    elif pivot == 'uv-half': cu, cv = 0.5, 0.5
    else: cu, cv = 0.0, 0.0
    a = math.radians(rot) * sign
    du, dv = u0 - cu, v0 - cv
    u = cu + du * math.cos(a) - dv * math.sin(a)
    v = cv + du * math.sin(a) + dv * math.cos(a)
    return QUAD[(int((u % 1) >= 0.5), int((v % 1) >= 0.5))]


def fit(path, plates):
    im = np.asarray(Image.open(path).convert('RGB'))
    for name, (x0, y0, x1, y1), SU, SV, OU, OV, rot in plates:
        pps = (x1 - x0) / 8.0
        samples = []
        for py in range(y0 + 3, y1 - 3, 3):
            for px in range(x0 + 3, x1 - 3, 3):
                c = classify(im[py, px])
                if c: samples.append(((x1 - px) / pps, (y1 - py) / pps, c))
        best = []
        for pivot in ('face-center', 'face-center-no-offset', 'uv-half', 'uv-origin'):
            for sign in (1, -1):
                ok = sum(predict(s, t, SU, SV, OU, OV, rot, pivot, sign) == c for s, t, c in samples)
                best.append((ok / max(1, len(samples)), pivot, sign))
        best.sort(reverse=True)
        print(f'{name:18} samples {len(samples):4}  ' + '  '.join(f'{p}/{"+" if s > 0 else "-"}={r:.2f}' for r, p, s in best[:3]))


fit(sys.argv[1], [
    ('PivotTiles4_45', (355, 380, 505, 528), 4, 4, 0, 0, 45),
    ('Aniso8x4_45', (578, 380, 727, 528), 8, 4, 0, 0, 45),
    ('Aniso8x4_0', (802, 380, 950, 528), 8, 4, 0, 0, 0),
    ('Offset2_90', (1023, 380, 1173, 528), 8, 8, 2, 0, 90),
    ('Rot90 (row 1)', (578, 119, 727, 267), 8, 8, 0, 0, 90),
    ('Rot45 (row 1)', (802, 119, 950, 267), 8, 8, 0, 0, 45),
    ('Rot30 (row 1)', (1023, 119, 1173, 267), 8, 8, 0, 0, 30),
])
