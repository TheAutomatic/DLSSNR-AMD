#!/usr/bin/env python3
"""Build the Linux network for one GPU architecture from its pipelines.json.

RDNA4 sources live in linux/shaders/rdna4; RDNA3 / RDNA3.5 reuse the shared windows/shaders/rdna3 sources.

    build_network.py <arch> [--network NAME] [--out DIR] [--check DIR]

Writes (default build/linux/<arch>/network, with --network build/linux/<arch>/network-NAME):
    g_<name>.spv + network marker files    the network, what --spv-dir points at
    runtime/                                 the arch-neutral passes (linux/shaders/passes)
    g_<name>_grade.spv                      style_grade: the post block with the Natural/Cinematic grade
    g_<name>_grade_accel.spv                the same grade in closed form ([Network] Style Grade Acceleration)
    temporal/                                the temporal variants (+ their _grade twins) and the motion estimator

The host must be compiled with the same constants: linux/build/arch/<arch>.sh.
Without --network, build the shaders for CC_SMALL_FP8 and CC_SILVER_AARDWOLD.
With --network NAME, apply pipelines-NAME.json to pipelines.json.
NAME is CC_SILVER_AARDWOLD_OPTIMIZED or CC_SMALL_FP8_OPTIMIZED.
Each overlay uses block-routes.txt for the specialized encoder kernels.
The default network supplies the runtime passes.
--check DIR compares every network SPV and marker with DIR byte for byte and
lists the differences (exit 1 if any).
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

R = Path(__file__).resolve().parents[2]
# the runtime's own passes around the network (it runs the network only: the composition is RenoDX's stage's and the
# wilsjo2 flow's): the alpha restore, the depth guide's copy and the blit for compute-only command buffers
RUNTIME = ['runtime_alpha', 'runtime_depth', 'runtime_blit']
MOTION = ['motion_luma', 'motion_estimate']
NETWORKS = ["CC_SILVER_AARDWOLD_OPTIMIZED", "CC_SMALL_FP8_OPTIMIZED"]

# Every glslang run of this build is queued (glslang) and run at the end (run_queued), NR_SHADER_JOBS at a time - by
# default the CPUs shared with the steps linux/build/parallel.sh runs beside this one (CPUs / its NR_JOBS); each run
# writes a file of its own, so the outputs do not depend on the order. A failure stops the build with that compiler's
# messages (the first failure in queue order).
_queue = []


def _jobs():
    if os.environ.get('NR_SHADER_JOBS'):
        return max(1, int(os.environ['NR_SHADER_JOBS']))
    return max(1, (os.cpu_count() or 1) // max(1, int(os.environ.get('NR_JOBS') or 1)))


def run_queued():
    work, _queue[:] = list(_queue), []
    with ThreadPoolExecutor(_jobs()) as pool:
        for f in [pool.submit(_compile, *a, **k) for a, k in work]:
            f.result()


def glslang(*a, **k):
    _queue.append((a, k))


def shader_root(arch):
    # RDNA3 / RDNA3.5 share the Windows build's RDNA3 shader sources (like windows/data/aco/rdna3 weights).
    base = 'windows' if arch == 'rdna3' else 'linux'
    return R / base / 'shaders' / arch


def _compile(arch, src, defines, out):
    cmd = [str(R / 'toolchain/glslang/bin/glslang'), '-V', '--target-env', 'vulkan1.3',
           '-I' + str(shader_root(arch) / 'include'), '-I' + str(R / 'linux/shaders/passes/include')]
    cmd += ['-D' + d for d in defines] + [str(src), '-o', str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'glslang failed on {src}:\n{r.stdout}{r.stderr}')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('arch')
    ap.add_argument('--network', choices=NETWORKS)
    ap.add_argument('--out', type=Path)
    ap.add_argument('--check', type=Path)
    a = ap.parse_args()
    src_root = shader_root(a.arch)
    table = json.loads((src_root / 'pipelines.json').read_text())
    overlay = a.network or ''
    if overlay:
        i4 = json.loads((src_root / f'pipelines-{overlay}.json').read_text())
        default = table['pipelines']
        def derive(e, c):
            return dict(e, defines=[x for x in e['defines'] if x not in c.get('remove', [])] + c.get('add', []))
        assert not set(i4['change']) - set(default), 'pipelines-%s.json changes unknown pipelines' % overlay
        table['pipelines'] = {k: derive(e, i4['change'].get(k, {})) for k, e in default.items()}
        # a new pipeline: a base pipeline's source and defines plus "add", or a source of its own with its own defines
        table['pipelines'].update({k: dict(source=c['source'], defines=list(c['defines'])) if 'source' in c
                                   else derive(default[c['base']], c) for k, c in i4['new'].items()})
        for name in i4.get('omit', []):
            del table['pipelines'][name]
        table['markers'].update(i4.get('markers', {}))
    out = a.out or R / 'build/linux' / a.arch / (f'network-{overlay}' if overlay else 'network')
    if out.exists():
        shutil.rmtree(out)
    (out / 'runtime').mkdir(parents=True)
    (out / 'temporal').mkdir()

    pipelines = table['pipelines']
    # post_no_out1 in the manifest tells the host that the post kernels never write their second output (it makes
    # that image 1x1): it has to say what they are built with.
    consts = dict(r.split() for r in table['markers']['shader-constants.txt'][1:])
    if consts.get('post_no_out1') == '1' and 'NR_POST_NO_OUT1=1' not in pipelines['fswinimagepost32']['defines']:
        sys.exit('pipelines.json: post_no_out1 1, but fswinimagepost32 is built without NR_POST_NO_OUT1=1')
    for name, e in pipelines.items():
        glslang(a.arch, src_root / e['source'], e['defines'], out / f'g_{name}.spv')
    for name, text in table['markers'].items():
        (out / name).write_text('\n'.join(text) + '\n' if isinstance(text, list) else text + '\n')
    for name, v in table['variants'].items():
        base = pipelines[v['base']]
        glslang(a.arch, src_root / base['source'], base['defines'] + v['add'],
                out / 'temporal' / f'{name}.spv')
    grade = table['style_grade']
    grade_variants = [('_grade', grade['add'])]
    if 'accel_add' in grade:
        grade_variants.append(('_grade_accel', grade['accel_add']))
    for suffix, add in grade_variants:
        for name in grade['pipelines']:
            e = pipelines[name]
            glslang(a.arch, src_root / e['source'], e['defines'] + add, out / f'g_{name}{suffix}.spv')
        for name in grade['variants']:
            base = pipelines[table['variants'][name]['base']]
            glslang(a.arch, src_root / base['source'],
                    base['defines'] + table['variants'][name]['add'] + add, out / 'temporal' / f'{name}{suffix}.spv')
    for k in MOTION:
        glslang(a.arch, R / 'linux/shaders/passes' / f'{k}.comp', [], out / 'temporal' / f'{k}.spv')
    shutil.copy2(out / 'shader-constants.txt', out / 'temporal' / 'shader-constants.txt')
    consth = sorted(k for k, e in pipelines.items() if 'NR_CONSTH=1' in e['defines'])
    if consth:
        (out / 'const-heads.txt').write_text('\n'.join(consth) + '\n')
    if overlay:
        fixp = sorted(k for k, e in pipelines.items() if 'NR_FIXP=1' in e['defines'])
        if fixp or overlay == 'CC_SILVER_AARDWOLD_OPTIMIZED':
            (out / 'fixed-attention.txt').write_text('\n'.join(fixp) + '\n')
        # the pipelines with the int4 QKV products: the host runs them only on layers that have the tables (nr_graph.cpp)
        q4 = sorted(k for k, e in pipelines.items() if 'NR_SWQ4=1' in e['defines'])
        if q4:
            (out / 'int4-qkv.txt').write_text('\n'.join(q4) + '\n')
        if i4.get('routes'):
            lines = []
            for r in i4['routes']:
                assert all(f'{k}{r["suffix"]}' in pipelines for k in r['kernels']), r
                lines.append(' '.join([r['suffix']] + r['kernels'] + [':'] + [str(b) for b in r['blocks']]))
            (out / 'block-routes.txt').write_text('\n'.join(lines) + '\n')
        (out / 'runtime').rmdir()
    else:
        for k in RUNTIME:
            glslang(a.arch, R / 'linux/shaders/passes' / f'{k}.comp', [], out / 'runtime' / f'{k}.spv')
    run_queued()
    print(f'{out}: {len(pipelines) + len(grade["pipelines"])} network pipelines, '
          f'{len(table["variants"]) + len(grade["variants"]) + len(MOTION)} temporal, '
          f'{0 if overlay else len(RUNTIME)} runtime')

    if a.check:
        bad = [p.name for p in sorted(out.iterdir()) if p.is_file()
               if not (a.check / p.name).is_file() or (a.check / p.name).read_bytes() != p.read_bytes()]
        print('check against', a.check, ':', 'identical' if not bad else 'DIFFERENT: ' + ' '.join(bad))
        sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
