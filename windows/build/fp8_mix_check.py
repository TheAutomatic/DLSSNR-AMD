#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Static SPIR-V build gate: reject modules mixing saturated and unsaturated FP8 conversions.

Under Khronos SPV_EXT_float8, OpFConvert targeting an 8-bit floating-point type
(scalar, vector, array, or cooperative matrix) carries the decoration
SaturatedToLargestFloat8NormalConversionEXT (4216) when clamping to FP8 max normal
instead of producing NaN on overflow. On AMD Windows LLPC, mixing both forms in
one module can mis-schedule MODE.FP16_OVFL across basic blocks and yield NaN.

Usage: fp8_mix_check.py <file.spv | directory> ...
"""

from __future__ import annotations

import os
import struct
import sys
from pathlib import Path

SPIRV_MAGIC = 0x07230203
SPIRV_HEADER_WORDS = 5

# Khronos SPIR-V core & SPV_KHR_cooperative_matrix / SPV_EXT_float8 opcodes and decorations.
OP_TYPE_FLOAT = 22
OP_TYPE_VECTOR = 23
OP_TYPE_ARRAY = 28
OP_TYPE_RUNTIME_ARRAY = 29
OP_TYPE_COOP_MATRIX_KHR = 4456
OP_DECORATE = 71
OP_DECORATION_GROUP = 73
OP_GROUP_DECORATE = 75
OP_FCONVERT = 115
DEC_SATURATED_FP8_EXT = 4216


def inspect_module(spv_path: Path) -> tuple[int, int]:
    """Return (saturated_fp8_count, unsaturated_fp8_count) for a SPIR-V binary."""
    raw = spv_path.read_bytes()
    if len(raw) < SPIRV_HEADER_WORDS * 4 or (len(raw) % 4) != 0:
        raise ValueError(f"{spv_path}: invalid SPIR-V byte length ({len(raw)})")

    magic_le = struct.unpack_from("<I", raw, 0)[0]
    if magic_le == SPIRV_MAGIC:
        endian = "<"
    elif struct.unpack_from(">I", raw, 0)[0] == SPIRV_MAGIC:
        endian = ">"
    else:
        raise ValueError(f"{spv_path}: bad SPIR-V magic 0x{magic_le:08x}")

    words = struct.unpack(f"{endian}{len(raw) // 4}I", raw)
    fp8_types: set[int] = set()
    decorated_sat: set[int] = set()
    sat_groups: set[int] = set()
    group_targets: list[tuple[int, tuple[int, ...]]] = []
    fconverts: list[tuple[int, int]] = []

    pos = SPIRV_HEADER_WORDS
    total_words = len(words)
    while pos < total_words:
        hdr = words[pos]
        wc = hdr >> 16
        op = hdr & 0xFFFF
        if wc == 0 or pos + wc > total_words:
            raise ValueError(f"{spv_path}: malformed instruction at word {pos}")

        if op == OP_TYPE_FLOAT and wc >= 3:
            if words[pos + 2] == 8:
                fp8_types.add(words[pos + 1])
        elif op in (OP_TYPE_VECTOR, OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY, OP_TYPE_COOP_MATRIX_KHR) and wc >= 3:
            if words[pos + 2] in fp8_types:
                fp8_types.add(words[pos + 1])
        elif op == OP_DECORATE and wc >= 3:
            if words[pos + 2] == DEC_SATURATED_FP8_EXT:
                decorated_sat.add(words[pos + 1])
        elif op == OP_DECORATION_GROUP and wc >= 2:
            if words[pos + 1] in decorated_sat:
                sat_groups.add(words[pos + 1])
        elif op == OP_GROUP_DECORATE and wc >= 2:
            group_targets.append((words[pos + 1], words[pos + 2 : pos + wc]))
        elif op == OP_FCONVERT and wc >= 4:
            fconverts.append((words[pos + 1], words[pos + 2]))

        pos += wc

    for group_id, targets in group_targets:
        if group_id in sat_groups or group_id in decorated_sat:
            decorated_sat.update(targets)

    sat_count = 0
    unsat_count = 0
    for result_type, result_id in fconverts:
        if result_type not in fp8_types:
            continue
        if result_id in decorated_sat:
            sat_count += 1
        else:
            unsat_count += 1
    return sat_count, unsat_count


def collect_spv_files(inputs: list[str]) -> list[Path]:
    found: list[Path] = []
    seen: set[Path] = set()
    for raw in inputs:
        p = Path(raw)
        if p.is_dir():
            for root, dirs, files in os.walk(p):
                dirs.sort()
                for name in sorted(files):
                    if name.endswith(".spv"):
                        fp = (Path(root) / name).resolve()
                        if fp not in seen:
                            seen.add(fp)
                            found.append(fp)
        elif p.is_file():
            fp = p.resolve()
            if fp not in seen:
                seen.add(fp)
                found.append(fp)
        else:
            raise FileNotFoundError(f"path not found: {raw}")
    return found


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print("usage: fp8_mix_check.py <file.spv | directory> ...", file=sys.stderr)
        return 2

    files = collect_spv_files(argv[1:])
    if not files:
        print("fp8_mix_check: no .spv files found", file=sys.stderr)
        return 2

    mixed: list[tuple[Path, int, int]] = []
    for spv in files:
        sat_n, unsat_n = inspect_module(spv)
        if sat_n > 0 and unsat_n > 0:
            mixed.append((spv, sat_n, unsat_n))

    for spv, sat_n, unsat_n in mixed:
        print(
            f"MIXED FP8 conversions: {spv} (saturated={sat_n}, unsaturated={unsat_n})",
            file=sys.stderr,
        )

    print(f"fp8_mix_check: {len(files)} modules checked, {len(mixed)} mixed")
    return 1 if mixed else 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
