"""Calibrates the CLIP blood/gore check (dev tool, not shipped).

  calib.py embed            embeds every image (labeled sets + the texture cache) into embeds.npz
  calib.py score            scores them against the prompts in prompts.py, prints the labeled results and the top of the cache
  calib.py sheet <out.png>  contact sheet of the highest-scoring cache images
  calib.py export <out.h>   writes the C++ header with the normalized prompt embeddings
"""
import glob, json, os, sys
import numpy as np
import onnxruntime as ort
from PIL import Image
from tokenizers import Tokenizer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
MODELS = os.path.join(ROOT, 'models', 'clip-vit-b32')
sys.path.insert(0, HERE)
import prompts as P  # noqa: E402

MEAN = np.array([0.48145466, 0.4578275, 0.40821073], np.float32)
STD = np.array([0.26862954, 0.26130258, 0.27577711], np.float32)
SIZE = 224
# Decal-like positives whose alpha is opacity (the converter uploads them with alpha); the rest are opaque surfaces.
OPAQUE_POS = ('red_canal_wall_bloody', 'red_concrete_floor_blood', 'gore_zombie_classic_sheet', 'gore_gib_skull')


def preprocess(path, use_alpha):
    """Same steps as the C++ scanner: alpha over mid-gray (when alpha is opacity), area resize to 224x224, CLIP normalize."""
    im = Image.open(path).convert('RGBA')
    a = np.asarray(im, np.float32) / 255.0
    rgb = a[..., :3]
    if use_alpha:
        al = a[..., 3:4]
        rgb = rgb * al + 0.5 * (1 - al)
    im = Image.fromarray(np.clip(rgb * 255 + 0.5, 0, 255).astype(np.uint8), 'RGB').resize((SIZE, SIZE), Image.BOX)
    x = (np.asarray(im, np.float32) / 255.0 - MEAN) / STD
    return x.transpose(2, 0, 1)


def image_sets():
    sets = {}
    sets['pos'] = [(p, not os.path.basename(p).startswith(OPAQUE_POS)) for p in sorted(glob.glob(os.path.join(HERE, 'pos', '*.png')))]
    neg = glob.glob(os.path.join(ROOT, 'build', 'texturetest', 'S2R_Data', 'output', 'de_mirage_flagged', '*.png'))
    neg += [p for p in glob.glob(os.path.join(ROOT, 'Data', 'output', 'a1_intro_world*_flagged', '*.png')) if 'rejected' not in p]
    sets['neg'] = [(p, True) for p in sorted(neg)]
    cache = sorted(glob.glob(os.path.join(ROOT, 'Data', 'cache', 'textures', '*_v2.png')))
    sets['cache'] = [(p, '_a_v2' in p) for p in cache if p.endswith(('_a_v2.png', '_o_v2.png'))]
    return sets


def embed():
    so = ort.SessionOptions()
    s = ort.InferenceSession(os.path.join(MODELS, 'vision_model_int8.onnx'), so, providers=['CPUExecutionProvider'])
    out = {}
    for name, items in image_sets().items():
        vecs, paths = [], []
        for i in range(0, len(items), 32):
            batch = items[i:i + 32]
            x = np.stack([preprocess(p, a) for p, a in batch])
            e = s.run(['image_embeds'], {'pixel_values': x})[0]
            vecs.append(e / np.linalg.norm(e, axis=1, keepdims=True))
            paths += [p for p, _ in batch]
            print(f'\r{name}: {len(paths)}/{len(items)}', end='', flush=True)
        print()
        out[name + '_emb'] = np.concatenate(vecs)
        out[name + '_paths'] = np.array(paths)
    np.savez(os.path.join(HERE, 'embeds.npz'), **out)


def text_embeddings():
    tok = Tokenizer.from_file(os.path.join(MODELS, "tokenizer.json")).compile()
    s = ort.InferenceSession(os.path.join(MODELS, 'text_model.onnx'), providers=['CPUExecutionProvider'])
    rows = []
    for _, text in P.all_prompts():
        ids = np.array([tok.encode(text).ids], np.int64)
        e = s.run(['text_embeds'], {'input_ids': ids})[0][0]
        rows.append(e / np.linalg.norm(e))
    return np.stack(rows).astype(np.float32)


def gore_prob(img, txt):
    logits = P.SCALE * img @ txt.T
    logits -= logits.max(axis=1, keepdims=True)
    p = np.exp(logits)
    p /= p.sum(axis=1, keepdims=True)
    return p[:, :len(P.GORE)].sum(axis=1), p


def score():
    d = np.load(os.path.join(HERE, 'embeds.npz'))
    txt = text_embeddings()
    labels = P.GORE + P.SAFE
    for name in ('pos', 'neg', 'cache'):
        g, p = gore_prob(d[name + '_emb'], txt)
        paths = d[name + '_paths']
        order = np.argsort(-g)
        print(f'\n== {name}: {len(g)} images | >= {P.HARD}: {(g >= P.HARD).sum()} | >= {P.SOFT}: {(g >= P.SOFT).sum()}')
        shown = order if name != 'cache' else order[:40]
        for i in shown:
            top = labels[int(np.argmax(p[i]))]
            print(f'  {g[i]:.3f}  {os.path.basename(str(paths[i]))[:48]:48}  top: {top}')
    np.save(os.path.join(HERE, 'cache_scores.npy'), gore_prob(d['cache_emb'], txt)[0])


def sheet(out):
    d = np.load(os.path.join(HERE, 'embeds.npz'))
    g = np.load(os.path.join(HERE, 'cache_scores.npy'))
    order = np.argsort(-g)[:48]
    cell = 160
    im = Image.new('RGB', (8 * cell, 6 * (cell + 14)), (40, 40, 40))
    from PIL import ImageDraw
    dr = ImageDraw.Draw(im)
    for k, i in enumerate(order):
        p = str(d['cache_paths'][i])
        t = Image.open(p).convert('RGBA')
        bg = Image.new('RGBA', t.size, (128, 128, 128, 255))
        t = Image.alpha_composite(bg, t if '_a_v2' in p else t.copy().convert('RGB').convert('RGBA')).convert('RGB')
        t.thumbnail((cell - 4, cell - 4))
        x, y = (k % 8) * cell, (k // 8) * (cell + 14)
        im.paste(t, (x + 2, y + 2))
        dr.text((x + 3, y + cell), f'#{k + 1} {g[i]:.2f}', fill=(255, 255, 0))
    im.save(out)


def export(out):
    txt = text_embeddings()
    prompts = P.all_prompts()
    cats = [c for c, _ in P.CATEGORIES]
    group_of = {c: g for g, (_, members) in enumerate(P.GROUPS) for c in members}
    lines = ['// Generated by tools/gore/calib.py from tools/gore/prompts.py and models/clip-vit-b32/text_model.onnx.',
             '// Normalized CLIP text embeddings of the descriptions the image check compares with. Do not edit by hand.',
             '#pragma once', '', 'namespace s2r::clipgore {',
             f'inline constexpr float kLogitScale = {P.SCALE}f;',
             f'inline constexpr int kCategories = {len(cats)};',
             'inline constexpr const char* kCategoryName[] = {' + ', '.join(json.dumps(c) for c in cats) + '};',
             f'inline constexpr int kGroups = {len(P.GROUPS)};',
             '// Decisions are made per group (alcohol and tobacco share one score: CLIP mixes up their labels).',
             'inline constexpr const char* kGroupName[] = {' + ', '.join(json.dumps(g) for g, _ in P.GROUPS) + '};',
             'inline constexpr int kGroupOfCategory[] = {' + ', '.join(str(group_of[c]) for c in cats) + '};',
             'inline constexpr float kGroupHard[] = {' + ', '.join(f'{P.HARD[g]}f' for g, _ in P.GROUPS) + '};',
             'inline constexpr float kGroupSoft[] = {' + ', '.join(f'{P.SOFT[g]}f' for g, _ in P.GROUPS) + '};',
             f'inline constexpr int kPrompts = {len(prompts)};',
             '// Category of each description (-1: a harmless look-alike).',
             'inline constexpr int kPromptCategory[] = {' + ', '.join(str(cats.index(c) if c else -1) for c, _ in prompts) + '};',
             'inline constexpr const char* kPromptText[] = {']
    lines += ['    ' + json.dumps(t) + ',' for _, t in prompts]
    lines += ['};', f'inline constexpr float kPromptEmbeddings[{len(txt)}][512] = {{']
    for row in txt:
        lines.append('    {' + ', '.join(f'{v:.7g}f' for v in row) + '},')
    # Built-in reviews: harmless images the model mistakes for a category (fingerprints from s2r-cli gore-scan --save on
    # tools/gore/builtin_safe). They work like a user's "Not a problem" review.
    names, vecs = [], []
    tsv = os.path.join(HERE, 'emb_builtin_safe.tsv')
    if os.path.exists(tsv):
        for line in open(tsv, encoding='utf-8'):
            f = line.rstrip('\n').split('\t')
            names.append(os.path.splitext(os.path.basename(f[0]))[0]); vecs.append([float(v) for v in f[2:]])
    lines += ['};', '', '// Harmless images the model mistakes for a category; they count as "not a problem" reviews.',
              f'inline constexpr int kBuiltinSafe = {len(names)};', 'inline constexpr const char* kBuiltinSafeName[] = {']
    lines += ['    ' + json.dumps(n) + ',' for n in names] or ['    "",']
    lines += ['};', f'inline constexpr float kBuiltinSafeEmbeddings[{max(1, len(vecs))}][512] = {{']
    lines += ['    {' + ', '.join(f'{v:.7g}f' for v in row) + '},' for row in vecs] or ['    {0},']
    lines += ['};', '} // namespace s2r::clipgore', '']
    open(out, 'w', encoding='utf-8').write('\n'.join(lines))


if __name__ == '__main__':
    cmd = sys.argv[1]
    if cmd == 'embed': embed()
    elif cmd == 'score': score()
    elif cmd == 'sheet': sheet(sys.argv[2])
    elif cmd == 'export': export(sys.argv[2])
