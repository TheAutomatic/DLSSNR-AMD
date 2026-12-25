#!/usr/bin/env python3
"""A network's ACO records (windows/data/aco/<arch>/records, the int4 levels' int4/records): RADV's ACO machine code
of every network pipeline, one <FNV-1a 64 of the SPIR-V>.nrp each, which the Windows runtime's ACO Mode loads by that
name (nr_pipeline_binary.hpp, nr_pal_binary.hpp). RDNA4: NRPAL001 (gfx1201); RDNA3 / RDNA3.5: NRPAL002 (gfx1103, the
architecture at byte 76, scratch bytes a wave at 80).

    build_aco_records.py <gfx1201|phoenix> --spv DIR --out DIR [--windows-layout] [--compare DIR]

--spv: a network's SPIR-V as linux/build/build_network.py rdna4 (gfx1201) or windows/build/build_aco_network.py rdna3
(phoenix: RDNA3 captured as Phoenix, gfx1103) writes it; every g_*.spv and temporal/temporal_*.spv gets a record.
--out: a new folder; the records go into it, with records.json (per pipeline: relocated descriptor loads, int4
products, scratch). --windows-layout: the push constants of the g_gemm* and g_vitattn pipelines as the Windows host
lays them out (8 more bytes from dword 20 / dword 5): the records/ folders; without it the Linux layout: the
int4/records folders. --compare DIR: every record compared byte for byte with the one of the same name in DIR (exit 1
on a difference or a missing one).

Per pipeline:
- network_aco_capture.cpp creates the pipeline on RADV as the host's device would have it compiled, under the amdgpu
  noop drm-shim (nothing runs on a GPU); outer_aco/capture_dump.cpp keeps RADV's binary;
- outer_aco/aco_record.py reads RADV's ABI from it (user SGPRs, rsrc words, workgroup, LDS, scratch), checks the code
  and turns RADV's 32-bit address high words into reads of m0 (set by the record's prologue);
- image descriptor loads move from RADV's set layout (image slots 32-byte aligned, a combined image + sampler 64
  bytes, its sampler at +48) to the Windows driver's (16-byte aligned, 48 bytes, the sampler at +32), the loads found
  by following set 0's pointer through the scalar code;
- a pipeline with a .iu4 marker (the int4 levels) gets its int4 matrix products: gfx12 every
  v_wmma_i32_16x16x16_iu8 becomes the iu4 form; gfx11 the same, the clamp-marked one of each NR_I4_MMA2 pair pointed
  at its operands' last two registers. The marker's count (0: any) is checked.

Needs: a Mesa with RADV and the amdgpu noop drm-shim (NR_ACO_MESA, as build_d3d12_outer_aco.py),
g++ and toolchain/Vulkan-Headers for the two capture tools (built into a
temporary folder), llvm-objdump-21.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE / 'outer_aco'))
import aco_record  # noqa: E402
import build_d3d12_outer_aco as outer  # noqa: E402

# AMDGPU_GPU_ID of the drm-shim -> (llvm-objdump --mcpu, record magic, EF_AMDGPU_MACH or None)
TARGETS = {'gfx1201': ('gfx1201', b'NRPAL001', None), 'phoenix': ('gfx1103', b'NRPAL002', 0x44)}


def build_tools(tmp):
    vk = ROOT / 'toolchain' / 'Vulkan-Headers' / 'include'
    capture, dump = tmp / 'network_aco_capture', tmp / 'capture_dump.so'
    outer.run_checked(['g++', '-std=c++17', '-O2', f'-I{vk}', str(HERE / 'network_aco_capture.cpp'), '-o', str(capture),
                       '-l:libvulkan.so.1'])
    outer.run_checked(['g++', '-std=c++17', '-O2', '-shared', '-fPIC', f'-I{vk}',
                       str(HERE / 'outer_aco' / 'capture_dump.cpp'), '-ldl', '-o', str(dump)])
    return capture, dump


def capture(target, spvs, dump, tools):
    lib, icd, shim = outer.mesa_paths()
    env = dict(os.environ, VK_ICD_FILENAMES=icd, VK_DRIVER_FILES=icd, LD_LIBRARY_PATH=lib,
               LD_PRELOAD=f'{shim}:{tools[1]}', AMDGPU_GPU_ID=target, CAPTURE_DUMP=str(dump),
               MESA_SHADER_CACHE_DISABLE='true')
    # Match the outer kernel capture. RADV's extra compute-queue sampler
    # state is not part of the PAL or Direct argument layout.
    if target == 'gfx1201':
        env['radv_enable_custom_border_on_compute_queue'] = 'true'
    res = subprocess.run([str(tools[0])] + [str(p) for p in spvs], env=env, text=True, capture_output=True)
    if res.returncode != 0:
        raise RuntimeError(f'capture failed ({res.returncode}):\n{res.stdout}{res.stderr}')
    return res.stdout.splitlines()[0]


def kinds_of(spv):
    """set 0's descriptors in binding order: 'buffer', 'image' (storage image) or 'combined' (image + sampler)."""
    words = struct.unpack('<%dI' % (len(spv) // 4), spv)
    if words[0] != 0x07230203:
        raise ValueError('invalid SPIR-V magic')
    decorations, types, variables = {}, {}, {}
    p = 5
    while p < len(words):
        n, op = words[p] >> 16, words[p] & 65535
        if not n or p + n > len(words):
            raise ValueError('invalid SPIR-V instruction')
        a = words[p + 1:p + n]
        if op == 71 and len(a) == 3 and a[1] in (33, 34):
            decorations.setdefault(a[0], {})[a[1]] = a[2]
        if op in (25, 27, 32):
            types[a[0]] = (op, a[1:])
        if op == 59:
            variables[a[1]] = (a[0], a[2])
        p += n
    out = {}
    for ident, d in decorations.items():
        if 33 not in d:
            continue
        if d.get(34) != 0:
            raise ValueError('only descriptor set zero supported')
        pointer, storage = variables[ident]
        op, args = types[pointer]
        if storage == 12:
            kind = 'buffer'
        else:
            op, args = types[args[1]]
            if storage == 0 and op == 27:
                kind = 'combined'
            elif storage == 0 and op == 25 and args[5] == 2:
                kind = 'image'
            else:
                raise ValueError('unsupported descriptor type')
        if d[33] in out and out[d[33]] != kind:
            raise ValueError('conflicting descriptor declarations')
        out[d[33]] = kind
    return [out[b] for b in sorted(out)]


def layout_map(kinds):
    """(RADV byte offset, load width in bits) -> the Windows driver's byte offset, for every descriptor load a kernel
    may make, including several adjacent descriptors in one wider load."""
    radv = pal = 0
    out = {}
    for kind in kinds:
        if kind == 'buffer':
            out[(radv, 128)] = pal
            radv += 16
            pal += 16
            continue
        radv = (radv + 31) & ~31
        pal = (pal + 15) & ~15
        out[(radv, 256)] = pal
        if kind == 'combined':
            out[(radv + 48, 128)] = pal + 32
            radv += 64
            pal += 48
        else:
            radv += 32
            pal += 32
    byte_map = {o + i: n + i for (o, w), n in out.items() for i in range(w // 8)}
    for old in sorted(byte_map):
        for width in (128, 256, 512):
            span = [byte_map.get(old + i) for i in range(width // 8)]
            if span == list(range(byte_map[old], byte_map[old] + width // 8)):
                out[(old, width)] = byte_map[old]
    return out


def decode(code, exec_bytes, tmp, mcpu):
    asm = aco_record.disassemble(code[:exec_bytes], tmp, mcpu)
    return [(int(m.group(3), 16), m.group(1), m.group(2)) for m in map(aco_record.RE_LINE.match, asm.splitlines()) if m]


def descriptor_loads(name, info, code, kinds, decoded):
    """[(code offset, RADV offset, Windows offset)] of every s_load whose base holds set 0's pointer on every path."""
    if all(k == 'buffer' for k in kinds):
        return []
    if info['set0'] != 0:
        raise ValueError(f'{name}: set 0 pointer in s{info["set0"]}')
    layout = layout_map(kinds)
    byoff = {x[0]: x for x in decoded}
    order = [x[0] for x in decoded]
    nextoff = dict(zip(order, order[1:]))
    states = {order[0]: [frozenset({'DESC'}) if i == info['set0'] else frozenset({'OTHER'}) for i in range(128)]}
    pending = [order[0]]
    loads = {}
    while pending:
        off = pending.pop()
        _, op, args = byoff[off]
        state = list(states[off])
        parts = [p.strip() for p in args.split(',')]
        if op.startswith('s_load'):
            base = aco_record.sregs(parts[1])
            if len(base) != 2:
                raise ValueError(f'{name}: {off:#x} {op} {args}: base not a register pair')
            tags = state[base[0]]
            if 'DESC' in tags:
                if tags != frozenset({'DESC'}):
                    raise ValueError(f'{name}: {off:#x}: the set pointer on some paths only')
                width = {'s_load_b128': 128, 's_load_b256': 256, 's_load_b512': 512}.get(op)
                second = struct.unpack_from('<I', code, off + 4)[0]
                if not width or second & 0xff000000 != 0xf8000000:
                    raise ValueError(f'{name}: {off:#x} {op} {args}: unexpected descriptor load')
                old = second & 0xffffff
                if (old, width) not in layout:
                    raise ValueError(f'{name}: {off:#x} {op} {args}: no descriptor at RADV offset {old}')
                loads[off] = (off, old, layout[(old, width)])
        # every scalar write ends what a register held, but a move, which copies it
        nodst = op.startswith(('s_cmp', 's_bitcmp', 's_cbranch', 's_branch', 's_wait', 's_delay', 's_clause', 's_end',
                               's_sendmsg', 's_setreg', 's_barrier', 's_nop'))
        dest = aco_record.sregs(parts[0]) if op.startswith('s_') and not nodst else []
        if op in ('s_mov_b32', 's_mov_b64'):
            source = aco_record.sregs(parts[1])
            values = [state[i] for i in source] if source else []
            for j, i in enumerate(dest):
                state[i] = values[j] if j < len(values) else frozenset({'OTHER'})
        else:
            for i in dest:
                state[i] = frozenset({'OTHER'})
        succ = []
        if op.startswith('s_cbranch') or op == 's_branch':
            imm = struct.unpack_from('<I', code, off)[0] & 65535
            succ.append(off + 4 + 4 * (imm - 65536 if imm & 32768 else imm))
        if op not in ('s_branch', 's_endpgm') and off in nextoff:
            succ.append(nextoff[off])
        for t in succ:
            if t not in byoff:
                raise ValueError(f'{name}: {off:#x} branches to {t:#x}, not an instruction')
            prev = states.get(t)
            merged = state if prev is None else [p | q for p, q in zip(prev, state)]
            if prev is None or merged != prev:
                states[t] = merged
                pending.append(t)
    return [loads[i] for i in sorted(loads)]


def iu4_gfx12(code, decoded):
    """v_wmma_i32_16x16x16_iu8 -> v_wmma_i32_16x16x16_iu4 (opcode word 0xcc44 -> 0xcc4a)."""
    n = 0
    for off, op, _ in decoded:
        if op != 'v_wmma_i32_16x16x16_iu8':
            continue
        word = struct.unpack_from('<I', code, off)[0]
        if word >> 16 != 0xcc44:
            raise ValueError(f'{off:#x}: {word:08x} is not the iu8 product')
        struct.pack_into('<I', code, off, (word & 0xffff) | 0xcc4a0000)
        n += 1
    return n, 0


def iu4_gfx11(code, exec_bytes):
    """v_wmma_i32_16x16x16_iu8 (0xcc44) -> iu4 (0xcc45); the clamp-marked product of each NR_I4_MMA2 pair: clamp
    cleared, its A and B moved to the operands' last two registers. (count, marked)"""
    n = marked = 0
    o = 0
    while o + 8 <= exec_bytes:
        d1, d2 = struct.unpack_from('<II', code, o)
        if d1 >> 16 != 0xcc44:
            o += 4
            continue
        src0, src1, src2 = d2 & 0x1ff, (d2 >> 9) & 0x1ff, (d2 >> 18) & 0x1ff
        if (d1 & 0x7f00) != 0x4000 or (d2 >> 29) != 3 or src0 < 256 or src1 < 256 or (src2 < 256 and src2 != 128):
            o += 4
            continue
        if d1 & 0x8000:
            d1 &= ~0x8000
            d2 += 2 + (2 << 9)
            marked += 1
        d1 = (d1 & 0xffff) | (0xcc45 << 16)
        struct.pack_into('<II', code, o, d1, d2)
        n += 1
        o += 8
    return n, marked


def pack(name, info, code, spv_key, magic, mach, windows_layout):
    inline = info['inline']
    if mach is None:
        slots = [info['set0']] + [reg for reg, _ in inline]
        if info['push'] >= 0:
            slots.append(info['push'])
        if info['grid'] >= 0:
            slots.extend(range(info['grid'], info['grid'] + 3))
        if sorted(slots) != list(range(info['user_sgprs'])):
            raise ValueError(f'{name}: unsupported user SGPR layout {slots}')
    push_bytes = info['push_bytes']
    threshold = 20 if name.startswith('g_gemm') else 5 if name == 'g_vitattn.spv' else None
    if windows_layout and threshold is not None:
        if info['push'] != -1:
            raise ValueError(f'{name}: push constants through a pointer, the Windows layout needs them inline')
        inline = [[reg, dw + (2 if dw >= threshold else 0)] for reg, dw in inline]
        push_bytes += 8
    h = bytearray(96)
    h[:8] = magic
    struct.pack_into('<QQ', h, 8, spv_key, outer.fnv64(code))
    struct.pack_into('<8I', h, 24, info['rsrc1'], info['rsrc2'], info['rsrc3'], info['exec_bytes'],
                     info['workgroup_size'], info['shared_bytes'], push_bytes, info['user_sgprs'])
    struct.pack_into('<3i2I', h, 56, info['set0'], info['push'], info['grid'], len(inline), len(code))
    if mach is not None:
        struct.pack_into('<II', h, 76, mach, info['scratch_bytes'])
    return bytes(h) + b''.join(struct.pack('<2i', *x) for x in inline) + code


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('target', choices=sorted(TARGETS))
    ap.add_argument('--spv', type=Path, required=True)
    ap.add_argument('--out', type=Path, required=True)
    ap.add_argument('--windows-layout', action='store_true')
    ap.add_argument('--compare', type=Path)
    a = ap.parse_args()
    mcpu, magic, mach = TARGETS[a.target]
    if a.out.exists():
        sys.exit(f'{a.out} exists')
    spvs = {}
    for p in sorted(a.spv.glob('g_*.spv')) + sorted((a.spv / 'temporal').glob('temporal_*.spv')):
        spvs.setdefault(outer.fnv64(p.read_bytes()), p)
    if not spvs:
        sys.exit(f'{a.spv}: no network SPIR-V')
    a.out.mkdir(parents=True)
    log, same, differ = [], 0, []
    with tempfile.TemporaryDirectory(prefix='aco_records_') as td:
        tmp = Path(td)
        dump = tmp / 'dump'
        dump.mkdir()
        device = capture(a.target, sorted(spvs.values()), dump, build_tools(tmp))
        for key, spv in sorted(spvs.items(), key=lambda kv: kv[1].name):
            name, hexkey = spv.name, f'{key:016x}'
            if not (dump / f'{hexkey}.blob').is_file():
                raise RuntimeError(f'{name}: not captured')
            info, code = aco_record.record(dump, hexkey, name, tmp / 'scan.o', mcpu, network=True)
            code = bytearray(code)
            spv_bytes = spv.read_bytes()
            decoded = decode(bytes(code), info['exec_bytes'], tmp / 'scan.o', mcpu)
            loads = descriptor_loads(name, info, bytes(code), kinds_of(spv_bytes), decoded)
            for off, _, new in loads:
                struct.pack_into('<I', code, off + 4, 0xf8000000 | new)
            iu4 = marked = 0
            marker = Path(str(spv) + '.iu4')
            if marker.is_file():
                want = int(marker.read_text())
                if mach is None:
                    iu4, marked = iu4_gfx12(code, decoded)
                    ok = iu4 and (want == 0 or iu4 == want)
                else:
                    iu4, marked = iu4_gfx11(code, info['exec_bytes'])
                    ok = iu4 and 2 * marked == iu4 and (want == 0 or iu4 == want)
                if not ok:
                    raise ValueError(f'{name}: {iu4} int4 products, {marked} marked (marker {want})')
            body = pack(name, info, bytes(code), key, magic, mach, a.windows_layout)
            (a.out / f'{hexkey}.nrp').write_bytes(body)
            log.append({'spv': str(spv.relative_to(a.spv)), 'key': hexkey, 'relocated': len(loads), 'iu4': iu4,
                        'scratch': info['scratch_bytes']})
            if a.compare:
                ref = a.compare / f'{hexkey}.nrp'
                if ref.is_file() and ref.read_bytes() == body:
                    same += 1
                else:
                    differ.append(f'{"differs" if ref.is_file() else "not there"}: {hexkey}.nrp ({name})')
    (a.out / 'records.json').write_text(json.dumps(log, indent=1) + '\n')
    print(f'{a.out}: {len(log)} records ({device}), {sum(1 for r in log if r["relocated"])} with relocated '
          f'descriptor loads, {sum(1 for r in log if r["iu4"])} with int4 products'
          + (f'; vs {a.compare}: {same} identical, {len(differ)} not' if a.compare else ''))
    for line in differ:
        print('   ', line)
    return 1 if differ else 0


if __name__ == '__main__':
    raise SystemExit(main())
