"""Evaluates the combined alcohol + tobacco score (dev)."""
import os, sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tune2 as T, prompts as P  # noqa: E402
txt = T.text_embeddings(); texts = [t for _, t in P.all_prompts()]
sn, se = T.load('emb_sets.tsv'); cn, ce = T.load('emb_cache.tsv', True); nn, ne = T.load('emb_neg.tsv')
def combo(e):
    s, top = T.scores(e, txt); return s['alcohol'] + s['tobacco'], top
ss, _ = combo(se); cs, ct = combo(ce); ns, _ = combo(ne)
clear = T.CLEAR['alcohol'] + T.CLEAR['tobacco']
cl = sorted([(n, v) for n, v in zip(sn, ss) if n.startswith(clear)], key=lambda x: x[1])
print('clear alcohol/tobacco examples (lowest first):', ', '.join(f'{n[:-6][4:30]}={v:.2f}' for n, v in cl))
print('neg_ set, highest:', ', '.join(f'{n[:-6][4:26]}={v:.2f}' for n, v in sorted([(n, v) for n, v in zip(sn, ss) if n.startswith('neg_')], key=lambda x: -x[1])[:5]))
print('flagged previews (a1/mirage), highest:', ', '.join(f'{n[:24]}={v:.2f}' for n, v in sorted(zip(nn, ns), key=lambda x: -x[1])[:6]))
for thr in (0.4, 0.5, 0.6, 0.7):
    print(f'  threshold {thr}: clear caught {sum(v >= thr for _, v in cl)}/{len(cl)}, cache over {int((cs >= thr).sum())}')
order = np.argsort(-cs)
print('cache top:')
for i in order[:int(sys.argv[1]) if len(sys.argv) > 1 else 14]:
    print(f'   {cs[i]:.3f} {cn[i][:16]}  {texts[ct[i]]}')
