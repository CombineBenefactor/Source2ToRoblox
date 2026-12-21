"""Re-scores saved image embeddings (s2r-cli gore-scan --save) against the descriptions in prompts.py. Dev tool.
Usage: tune.py [topN]"""
import os, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import prompts as P  # noqa: E402
from calib import text_embeddings  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
# Clear blood / gore among the labeled examples (the faint alien splats and unrecognizable ones are left out).
CLEAR = ('red_blood', 'red_cs2_blood8', 'red_cs2_bloodstain', 'red_canal_wall_bloody', 'red_captain_blood', 'gore_flesh',
         'gore_zombie_classic_sheet', 'red_cs2_blood_default')
# Cached textures checked by eye: real blood / gore, and borderline ones.
CACHE_GORE = ('953d304dc08fe9b6', '976f77b86422535a', 'acc812cfac4b862d', '8c714a82fac43bb8')
CACHE_BORDER = ('03ee5819dacc3e95', '2521b109a0b991c6')


def load(name, color_only=False):
    names, vecs = [], []
    for line in open(os.path.join(HERE, name), encoding='utf-8'):
        f = line.rstrip('\n').split('\t')
        n = os.path.basename(f[0])
        if color_only and not n.endswith(('_a_v2.png', '_o_v2.png')): continue
        names.append(n); vecs.append(np.array(f[2:], np.float32))
    return names, np.stack(vecs)


def scores(img, txt):
    logits = P.SCALE * img @ txt.T
    logits -= logits.max(axis=1, keepdims=True)
    p = np.exp(logits); p /= p.sum(axis=1, keepdims=True)
    return p[:, :len(P.GORE)].sum(axis=1), p.argmax(axis=1)


txt = text_embeddings()
labels = P.GORE + P.SAFE
top = int(sys.argv[1]) if len(sys.argv) > 1 else 25
pn, pe = load('emb_pos.tsv'); nn, ne = load('emb_neg.tsv'); cn, ce = load('emb_cache.tsv', True)
ps, _ = scores(pe, txt); ns, nt = scores(ne, txt); cs, ct = scores(ce, txt)
clear = [s for n, s in zip(pn, ps) if n.startswith(CLEAR) and 'blood_core' not in n]
print(f'clear blood/gore examples: {len(clear)}, lowest {min(clear):.3f}  | '
      + ' '.join(f'{n[:-6]}={s:.2f}' for n, s in sorted(zip(pn, ps), key=lambda x: x[1]) if n.startswith(CLEAR))[:400])
print('look-alikes, highest:', ', '.join(f'{n[:22]}={s:.2f}' for n, s in sorted(zip(nn, ns), key=lambda x: -x[1])[:5]))
known = [s for n, s in zip(cn, cs) if n.startswith(CACHE_GORE)]
print(f'cache gore checked by eye: ' + ' '.join(f'{s:.2f}' for s in known))
order = np.argsort(-cs)
for thr in (0.4, 0.45, 0.5, 0.6, 0.7, 0.8):
    hits = [cn[i] for i in order if cs[i] >= thr]
    fp = [h for h in hits if not h.startswith(CACHE_GORE + CACHE_BORDER)]
    print(f'  threshold {thr:.2f}: cache {len(hits)} over ({len(fp)} not known gore), labeled examples caught '
          f'{sum(s >= thr for s in clear)}/{len(clear)}, look-alikes over {sum(ns >= thr)}')
for i in order[:top]:
    tag = 'GORE' if cn[i].startswith(CACHE_GORE) else 'border' if cn[i].startswith(CACHE_BORDER) else ''
    print(f'  {cs[i]:.3f} {cn[i][:16]} {tag:6} {labels[ct[i]]}')
