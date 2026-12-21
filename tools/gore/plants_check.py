import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tune2 as T, prompts as P  # noqa: E402
txt = T.text_embeddings()
for f in ('emb_plants.tsv', 'emb_cache.tsv'):
    n, e = T.load(f, f == 'emb_cache.tsv')
    s, _ = T.scores(e, txt)
    order = sorted(range(len(n)), key=lambda i: -s['drugs'][i])[:4]
    print(f, 'highest drugs:', ', '.join(f'{n[i][:22]}={s["drugs"][i]:.2f}' for i in order))
