"""PKT-32: import a directory of console shader containers (*.<stage>.cdxil, e.g. Hydra's world capture) into the
corpus naming scheme <sha256>_<cs|ms|ps|vs>.dxbc, and count how many the own corpus lacks.

Usage: python -I tools/import_dxbc_corpus.py <source dir> <target dir> <own corpus dir>
Input data only; no code is taken from the source project.
"""
import hashlib, os, sys, collections
src, dst, own = sys.argv[1], sys.argv[2], sys.argv[3]
stage = {'compute':'cs','mesh':'ms','pixel':'ps','vertex':'vs'}
os.makedirs(dst, exist_ok=True)
own_names = set(os.listdir(own))
cnt = collections.Counter(); new = collections.Counter(); bad = []
for name in sorted(os.listdir(src)):
    if not name.endswith('.cdxil'): continue
    kind = name.split('.')[1]
    st = stage.get(kind)
    if not st: bad.append(name); continue
    data = open(os.path.join(src, name), 'rb').read()
    if data[:4] != b'DXBC': bad.append(name); continue
    h = hashlib.sha256(data).hexdigest()
    out = f'{h}_{st}.dxbc'
    with open(os.path.join(dst, out), 'wb') as f: f.write(data)
    cnt[st] += 1
    if out not in own_names: new[st] += 1
print('imported', dict(cnt), 'total', sum(cnt.values()))
print('not in own corpus', dict(new), 'total', sum(new.values()))
print('rejected', len(bad), bad[:5])
