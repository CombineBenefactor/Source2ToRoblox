"""Scores saved image embeddings (s2r-cli gore-scan --save) for every category in prompts.py. Dev tool.
  tune2.py [topN]               report
  tune2.py sheet <cat> <out>    contact sheet of the cache's top images for a category"""
import os, sys
import numpy as np
import onnxruntime as ort
from tokenizers import Tokenizer
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import prompts as P  # noqa: E402

MODELS = os.path.join(HERE, '..', '..', 'models', 'clip-vit-b32')
CLEAR = {
    'gore': ('red_blood1', 'red_blood2', 'red_blood3', 'red_blood4', 'red_blood5', 'red_blood6', 'red_blood7', 'red_blood8',
             'red_cs2_blood8', 'red_cs2_bloodstain', 'red_canal_wall_bloody', 'red_captain_blood', 'gore_flesh',
             'gore_zombie_classic_sheet', 'red_cs2_blood_default'),
    'alcohol': ('alc_chatka_vodka_poster', 'alc_cs2_wine_bottle_02', 'alc_cs2_wine_bottles_02', 'alc_cs2_wine_label',
                'alc_hla_bottle_00', 'alc_hla_vodka_billboard', 'alc_hla_vodka_bottle_0'),
    'tobacco': ('tob_hla_cigarette_pack', 'tob_hla_ashtray', 'tob_cs2_italy_ashtray'),
    'drugs': (),
}
CACHE_GORE = ('953d304dc08fe9b6', '976f77b86422535a', 'acc812cfac4b862d', '8c714a82fac43bb8')
CATS = [c for c, _ in P.CATEGORIES]


def load(name, color_only=False):
    names, vecs = [], []
    for line in open(os.path.join(HERE, name), encoding='utf-8'):
        f = line.rstrip('\n').split('\t')
        n = os.path.basename(f[0])
        if color_only and not n.endswith(('_a_v2.png', '_o_v2.png')): continue
        names.append(n); vecs.append(np.array(f[2:], np.float32))
    return names, np.stack(vecs)


def text_embeddings():
    tok = Tokenizer.from_file(os.path.join(MODELS, 'tokenizer.json')).compile()
    s = ort.InferenceSession(os.path.join(MODELS, 'text_model.onnx'), providers=['CPUExecutionProvider'])
    rows = []
    for _, text in P.all_prompts():
        e = s.run(['text_embeds'], {'input_ids': np.array([tok.encode(text).ids], np.int64)})[0][0]
        rows.append(e / np.linalg.norm(e))
    return np.stack(rows).astype(np.float32)


def scores(img, txt):
    cats = [c for c, _ in P.all_prompts()]
    logits = P.SCALE * img @ txt.T
    logits -= logits.max(axis=1, keepdims=True)
    p = np.exp(logits); p /= p.sum(axis=1, keepdims=True)
    out = {c: p[:, [i for i, x in enumerate(cats) if x == c]].sum(axis=1) for c in CATS}
    return out, p.argmax(axis=1)


def main():
    txt = text_embeddings()
    texts = [t for _, t in P.all_prompts()]
    top = int(sys.argv[1]) if len(sys.argv) > 1 else 10
    sn, se = load('emb_sets.tsv'); pn, pe = load('emb_pos.tsv'); nn, ne = load('emb_neg.tsv'); cn, ce = load('emb_cache.tsv', True)
    names = sn + pn; emb = np.concatenate([se, pe])
    s, _ = scores(emb, txt)
    ns, _ = scores(np.concatenate([ne, se[[i for i, n in enumerate(sn) if n.startswith('neg_')]]]), txt)
    negnames = nn + [n for n in sn if n.startswith('neg_')]
    cs, ct = scores(ce, txt)
    for c in CATS:
        clear = [(n, s[c][i]) for i, n in enumerate(names) if CLEAR[c] and n.startswith(CLEAR[c])]
        print(f'\n=== {c}  (hold >= {P.HARD[c]}, list >= {P.SOFT[c]})')
        if clear:
            clear.sort(key=lambda x: x[1])
            print(f'  clear examples: {sum(v >= P.HARD[c] for _, v in clear)}/{len(clear)} held, '
                  f'{sum(v >= P.SOFT[c] for _, v in clear)}/{len(clear)} at least listed; lowest: '
                  + ', '.join(f'{n[:-6][:26]}={v:.2f}' for n, v in clear[:4]))
        other = sorted([(n, s[c][i]) for i, n in enumerate(names) if not (CLEAR[c] and n.startswith(CLEAR[c]))], key=lambda x: -x[1])[:4]
        print('  highest other labeled: ' + ', '.join(f'{n[:-6][:26]}={v:.2f}' for n, v in other))
        lk = sorted(zip(negnames, ns[c]), key=lambda x: -x[1])[:4]
        print('  highest look-alikes:   ' + ', '.join(f'{n[:-6][:26]}={v:.2f}' for n, v in lk))
        order = np.argsort(-cs[c])
        print(f'  cache: {int((cs[c] >= P.HARD[c]).sum())} held, {int(((cs[c] >= P.SOFT[c]) & (cs[c] < P.HARD[c])).sum())} listed of {len(cn)}')
        for i in order[:top]:
            tag = ' (known gore)' if c == 'gore' and cn[i].startswith(CACHE_GORE) else ''
            print(f'    {cs[c][i]:.3f} {cn[i][:16]}{tag}  {texts[ct[i]]}')


def sheet(cat, out):
    from PIL import Image, ImageDraw
    txt = text_embeddings()
    cn, ce = load('emb_cache.tsv', True)
    cs, _ = scores(ce, txt)
    order = np.argsort(-cs[cat])[:40]
    cell = 150
    im = Image.new('RGB', (8 * cell, 5 * (cell + 12)), (40, 40, 40)); dr = ImageDraw.Draw(im)
    for k, i in enumerate(order):
        t = Image.open(os.path.join(HERE, '..', '..', 'Data', 'cache', 'textures', cn[i])).convert('RGB'); t.thumbnail((cell - 4, cell - 4))
        x, y = (k % 8) * cell, (k // 8) * (cell + 12); im.paste(t, (x + 2, y + 2)); dr.text((x + 2, y + cell - 1), f'#{k+1} {cs[cat][i]:.2f} {cn[i][:8]}', fill=(255, 255, 0))
    im.save(out)


if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'sheet': sheet(sys.argv[2], sys.argv[3])
    else: main()
