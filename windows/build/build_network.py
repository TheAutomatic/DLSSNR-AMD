#!/usr/bin/env python3
"""Build the Windows network (AMD proprietary driver, LLPC) from windows/shaders/<arch>/pipelines.json.

    build_network.py <arch> [--out DIR] [--check DIR]

Writes (default build/windows/<arch>/network):
    g_<name>.spv + the four marker files   the network, what --spv-dir points at
    runtime/                                 the passes around it (windows/shaders/passes)
    g_<name>_grade.spv                      style_grade: the post block with the Natural/Cinematic grade
    g_<name>_grade_accel.spv                the same grade in closed form ([Network] Style Grade Acceleration)
    temporal/                                the temporal variants (+ their _grade twins) and the motion estimator

LLPC leaves the large per-fragment loops of fswin_t.comp rolled and spills the arrays they
index to scratch, so every fswin_t pipeline is preprocessed (ffwd3_t, attn and vit_attn too: UNROLLED below),
its pair quantisation loops made
four-wide (windows/build/quad_quant_glsl.py; --no-quad keeps them; it also drops the f32 -> f16 -> f32
round trips RADV deletes anyway, NR_Q32_DIRECT=0 in the environment keeps them), fully unrolled
(windows/build/unroll_glsl.py) and compiled from the result.

The host must be compiled with the same constants: windows/build/arch/<arch>.sh.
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
# wilsjo2 flow's): the alpha restore, the depth guide's copy and the blit for compute-only command buffers; [Reuse]
# Every N + Split's passes (store, motion, fade measure, warp, its fixes, the cut detector, Blend, Snap)
RUNTIME = ['runtime_alpha', 'runtime_depth', 'runtime_blit', 'runtime_reuse_store', 'runtime_reuse_motion',
           'runtime_reuse_stat_max', 'runtime_reuse_stat', 'runtime_reuse_warp', 'runtime_reuse_warp_fix',
           'runtime_reuse_cut_terms', 'runtime_reuse_cut_sum', 'runtime_reuse_store_blend', 'runtime_reuse_snap_prep',
           'runtime_reuse_snap_box', 'runtime_reuse_snap_apply']
MOTION = ['motion_luma', 'motion_estimate']


QUAD = True   # --no-quad: the pair loops as written (A/B)
# The sources whose pipelines are unrolled (unroll_glsl.py) before glslang: fswin_t (LLPC spills the arrays its rolled
# loops index), and ffwd3_t, attn and vit_attn, so that no loop indexes an array of cooperative matrices with its
# loop variable.
UNROLLED = {'fswin_t.comp', 'ffwd3_t.comp', 'attn.comp', 'vit_attn.comp'}

# Every glslang run of this build is queued (glslang) and run at the end (run_queued), NR_SHADER_JOBS at a time - by
# default the CPUs shared with the steps windows/build/parallel.sh runs beside this one (CPUs / its NR_JOBS); each run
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


def _compile(arch, src, defines, out, unroll=False, network=False):
    if unroll or (network and QUAD):
        pre = out.with_suffix('.pre.comp')
        r = subprocess.run([str(R / 'toolchain/glslang/bin/glslang'), '-E', '-I' + str(R / 'windows/shaders' / arch / 'include'),
                            '-I' + str(R / 'windows/shaders/passes/include')] + ['-D' + d for d in defines] + [str(src)],
                           capture_output=True, text=True)
        if r.returncode:
            sys.exit(f'glslang -E failed on {src}:\n{r.stdout}{r.stderr}')
        pre.write_text(r.stdout)
        if QUAD:
            subprocess.run([sys.executable, str(R / 'windows/build/quad_quant_glsl.py'), str(pre), str(pre)],
                           check=True, stdout=subprocess.DEVNULL)
        if unroll:
            subprocess.run([sys.executable, str(R / 'windows/build/unroll_glsl.py'), str(pre), str(pre)],
                           check=True, stdout=subprocess.DEVNULL)
        src, defines = pre, []
    cmd = [str(R / 'toolchain/glslang/bin/glslang'), '-V', '--target-env', 'vulkan1.3',
           '-I' + str(R / 'windows/shaders' / arch / 'include'), '-I' + str(R / 'windows/shaders/passes/include')]
    cmd += ['-D' + d for d in defines] + [str(src), '-o', str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'glslang failed on {src}:\n{r.stdout}{r.stderr}')
    if unroll or (network and QUAD):
        src.unlink()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('arch')
    ap.add_argument('--out', type=Path)
    ap.add_argument('--define', action='append', default=[],
                    help='extra define for every network pipeline (diagnostics, e.g. NR_PROF_OFF=...)')
    ap.add_argument('--check', type=Path)
    ap.add_argument('--no-quad', action='store_true',
                    help='keep the pair quantisation loops (windows/build/quad_quant_glsl.py off)')
    a = ap.parse_args()
    global QUAD
    QUAD = not a.no_quad
    table = json.loads((R / 'windows/shaders' / a.arch / 'pipelines.json').read_text())
    out = a.out or R / 'build/windows' / a.arch / 'network'
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)

    pipelines = table['pipelines']
    # post_no_out1 in the manifest tells the host that the post kernels never write their second output (it makes
    # that image 1x1): it has to say what they are built with.
    consts = dict(r.split() for r in table['markers']['shader-constants.txt'][1:])
    if consts.get('post_no_out1') == '1' and 'NR_POST_NO_OUT1=1' not in pipelines['fswinimagepost32']['defines']:
        sys.exit('pipelines.json: post_no_out1 1, but fswinimagepost32 is built without NR_POST_NO_OUT1=1')
    for name, e in pipelines.items():
        glslang(a.arch, R / 'windows/shaders' / a.arch / e['source'], e['defines'] + a.define, out / f'g_{name}.spv',
                unroll=e['source'] in UNROLLED, network=True)
    for name, text in table['markers'].items():
        (out / name).write_text('\n'.join(text) + '\n' if isinstance(text, list) else text + '\n')
    (out / 'runtime').mkdir()
    (out / 'temporal').mkdir()
    for name, v in table['variants'].items():
        base = pipelines[v['base']]
        glslang(a.arch, R / 'windows/shaders' / a.arch / base['source'], base['defines'] + v['add'],
                out / 'temporal' / f'{name}.spv', unroll=base['source'] in UNROLLED, network=True)
    grade = table['style_grade']
    # _grade: the table form; _grade_accel: the same grade in closed form ([Network] Style Grade Acceleration)
    for suffix, add in (('_grade', grade['add']), ('_grade_accel', grade['accel_add'])):
        for name in grade['pipelines']:
            e = pipelines[name]
            glslang(a.arch, R / 'windows/shaders' / a.arch / e['source'], e['defines'] + a.define + add,
                    out / f'g_{name}{suffix}.spv', unroll=e['source'] in UNROLLED, network=True)
        for name in grade['variants']:
            base = pipelines[table['variants'][name]['base']]
            glslang(a.arch, R / 'windows/shaders' / a.arch / base['source'],
                    base['defines'] + table['variants'][name]['add'] + add, out / 'temporal' / f'{name}{suffix}.spv',
                    unroll=base['source'] in UNROLLED, network=True)
    for k in MOTION:
        glslang(a.arch, R / 'windows/shaders/passes' / f'{k}.comp', [], out / 'temporal' / f'{k}.spv')
    shutil.copy2(out / 'shader-constants.txt', out / 'temporal' / 'shader-constants.txt')
    for k in RUNTIME:
        glslang(a.arch, R / 'windows/shaders/passes' / f'{k}.comp', [], out / 'runtime' / f'{k}.spv')
    run_queued()
    print(f'{out}: {len(pipelines) + len(grade["pipelines"])} network pipelines, '
          f'{len(table["variants"]) + len(grade["variants"]) + len(MOTION)} temporal, '
          f'{len(RUNTIME)} runtime')

    if a.check:
        bad = [p.name for p in sorted(out.iterdir()) if p.is_file()
               if not (a.check / p.name).is_file() or (a.check / p.name).read_bytes() != p.read_bytes()]
        print('check against', a.check, ':', 'identical' if not bad else 'DIFFERENT: ' + ' '.join(bad))
        sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
