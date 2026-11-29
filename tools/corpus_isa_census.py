"""PKT-32: instruction census of a shader corpus through `xsx_shader_corpus_tool --dump-isa`.

Counts the instruction classes of the shader-package findings (P0-02 cache invalidations, P0-03 byte/short stores,
P1-12 DPP controls, S-02 PC changes, S-07 hardware registers, S-08 lds/tfe/lwe, BVH, scratch) and FLAT/GLOBAL/SCRATCH
offsets outside the 12-bit gfx10 range (H-01). Writes a JSON report.

Usage: python -I tools/corpus_isa_census.py <absolute path to xsx_shader_corpus_tool.exe> <corpus dir> <report.json>
"""
import collections, concurrent.futures as cf, json, os, re, subprocess, sys
tool, corpus, out = sys.argv[1], sys.argv[2], sys.argv[3]
files = sorted(f for f in os.listdir(corpus) if f.endswith('.dxbc'))
line_re = re.compile(r'^\s*\d+:\s+(\S+)(.*)$')
def scan(name):
    p = subprocess.run([tool, '--dump-isa', os.path.join(corpus, name)], capture_output=True, text=True, errors='replace')
    mnem = collections.Counter(); feat = collections.Counter(); dpp = collections.Counter()
    for line in p.stdout.splitlines():
        m = line_re.match(line)
        if not m: continue
        op, rest = m.group(1), m.group(2)
        mnem[op] += 1
        if op in ('buffer_gl0_inv', 'buffer_gl1_inv'): feat['P0-02 ' + op] += 1
        if re.search(r'_store_(byte|short)', op) and not op.startswith('ds_'): feat['P0-03 ' + op] += 1
        if op.startswith('ds_write_b8') or op.startswith('ds_write_b16'): feat['LDS byte/short store'] += 1
        for tok in ('quad_perm', 'row_shl', 'row_shr', 'row_ror', 'row_mirror', 'row_half_mirror', 'row_share', 'row_xmask',
                    'row_bcast', 'wave_shl', 'wave_shr', 'wave_rol', 'wave_ror', 'dpp8', 'bound_ctrl', 'fi:1'):
            if tok in rest: dpp[tok] += 1
        if op.startswith(('s_swappc', 's_setpc', 's_getpc')): feat['S-02 ' + op] += 1
        if op.startswith(('s_getreg', 's_setreg')): feat['S-07 ' + op] += 1
        for tok in (' lds', ' tfe', ' lwe'):
            if re.search(r'(^|\s)' + tok.strip() + r'(\s|$)', rest): feat['S-08' + tok] += 1
        if op.startswith('image_bvh'): feat['BVH ' + op] += 1
        if op.startswith('scratch_'): feat['scratch flat'] += 1
        if op.startswith(('v_readlane', 'v_writelane', 'v_readfirstlane')): feat['lane access'] += 1
        if op.startswith(('global_', 'scratch_')):
            o = re.search(r'offset:(-?\d+)', rest)
            if o and not -2048 <= int(o.group(1)) <= 2047: feat['H-01 ' + op.split('_')[0] + ' offset outside gfx10 range'] += 1
    return name, mnem, feat, dpp, p.returncode
tot_m = collections.Counter(); tot_f = collections.Counter(); tot_d = collections.Counter()
shaders_with = collections.Counter(); fails = []
with cf.ThreadPoolExecutor(12) as ex:
    for name, m, f, d, rc in ex.map(scan, files):
        if rc != 0: fails.append(name)
        tot_m.update(m); tot_f.update(f); tot_d.update(d)
        for k in f: shaders_with[k] += 1
        for k in d: shaders_with['DPP ' + k] += 1
res = {'files': len(files), 'dump_failures': fails, 'features': dict(tot_f), 'shaders_with': dict(shaders_with),
       'dpp_tokens': dict(tot_d), 'distinct_mnemonics': len(tot_m), 'top_mnemonics': tot_m.most_common(40),
       'all_mnemonics': dict(tot_m)}
json.dump(res, open(out, 'w'), indent=1)
print('files', len(files), 'dump failures', len(fails))
for k in sorted(shaders_with): print(f'{k:40s} shaders={shaders_with[k]:5d} insts={tot_f.get(k, tot_d.get(k[4:], 0))}')
