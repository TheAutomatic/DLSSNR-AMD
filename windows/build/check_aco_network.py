#!/usr/bin/env python3
# Checks SPIR-V built by windows/build/build_aco_network.py (a level's --out folder) against the ACO stand-ins of that
# level (windows/data/aco/<arch>/<level>/shaders: each .spv an interface shell naming its record, OpModuleProcessed
# "nr-aco-record <FNV-1a 64 of the real SPIR-V>"). Per file: the built SPIR-V's FNV-1a 64 == the stand-in's record key;
# marker files (every non-.spv file) byte for byte; files only on one side listed; every key has a record <key>.nrp in
# one of the record folders given (RDNA3: records/, the int4 levels int4/records/).
#   check_aco_network.py <built folder> <stand-in folder> <records folder> [<records folder> ...]
# Prints one summary line (and the differing / missing files); exit 1 on any difference.
import re, sys
from pathlib import Path


def fnv(b):
    h = 1469598103934665603
    for x in b:
        h = ((h ^ x) * 1099511628211) & 0xffffffffffffffff
    return h


built, ref, recs = Path(sys.argv[1]), Path(sys.argv[2]), [Path(p) for p in sys.argv[3:]]
B = {p.relative_to(built).as_posix() for p in built.rglob('*') if p.is_file()}
S = {p.relative_to(ref).as_posix() for p in ref.rglob('*') if p.is_file()}
bad = []
same_key = same_marker = same_spv = 0
for rel in sorted(B & S):
    b, s = (built / rel).read_bytes(), (ref / rel).read_bytes()
    if rel.endswith('.spv'):
        m = re.search(rb'nr-aco-record ([0-9a-f]{16})', s)
        if not m:
            if b == s:
                same_spv += 1
            else:
                bad.append(f'{rel}: real SPIR-V differs')
            continue
        key = m.group(1).decode()
        if '%016x' % fnv(b) != key:
            bad.append(f'{rel}: built {fnv(b):016x} != stand-in {key}'); continue
        if not any((r / f'{key}.nrp').is_file() for r in recs):
            bad.append(f'{rel}: no record {key}.nrp'); continue
        same_key += 1
    elif b == s:
        same_marker += 1
    else:
        bad.append(f'{rel}: marker differs')
for rel in sorted(B - S): bad.append(f'{rel}: built only')
for rel in sorted(S - B): bad.append(f'{rel}: stand-in only')
print(f'{built.name} vs {ref}: {same_key} SPIR-V == their stand-ins\' records, {same_spv} real SPIR-V and {same_marker} markers identical, {len(bad)} differences')
for x in bad: print('   ', x)
sys.exit(1 if bad else 0)
