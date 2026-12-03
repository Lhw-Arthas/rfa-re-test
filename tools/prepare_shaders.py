"""Prepare the default variant of every game shader for a build, once, before play.

tools/ard_shaders.py finds every shader in the game's .ard archives and the add-on content. Each shader gets its default
variant: every texture slot a 2D texture, float vertex inputs and colour outputs. tools/data/shader-variants-xc3-2.2.1.bin.gz
adds the variants met in play (a record file of runtime/gfx_shader.c: code hashes and bind-state answers, no game code);
the translation adds those it can derive from each shader (gfx_shader.c derive_variants); --list adds the variants of a
MacNativeGames-format shader list. The result goes next to the build's
xc3.exe in the record layouts of runtime/gfx_shader.c ("answers met in play"):

    seed-programs.bin  "XC3SPRG": stage, length, c1 length, runtime code hash, control section, code, c1
    seed-answers.bin   "XC3SANS": stage, code hash, input id (zero: the runtime computes it), answers, priority

Then it runs `xc3.exe --prepare-shaders`, which translates every record into shader-prepared.bin (one record per variant,
in priority order) and builds every variant's stage library or compute pipeline once, so the GPU driver's own disk cache
holds them (vk_pipeline.c "stage library prebuild"). The seed files are deleted after a successful run, and
tools/pipeline_list.py install adds the pipelines met in play (tools/data/pipeline-keys-xc3-2.2.1.bin.gz) to the build's
pipeline-keys.bin, which the first start builds.

Game-derived output stays in the build directory (ignored). Needs Python 3.14 (compression.zstd), so run it in .venv-py314:

    .venv-py314\\Scripts\\python tools\\prepare_shaders.py build\\upd [--root build\\extracted\\upd] [--list <tsv>] [--no-run]

--root is a folder with romfs/ and aoc/, as an install folder or build/extracted/<version> has them.
"""
import argparse
import gzip
import hashlib
import json
import os
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
while not (ROOT / 'tools' / 'ard_shaders.py').is_file() and ROOT != ROOT.parent:
    ROOT = ROOT.parent
sys.path.insert(0, str(ROOT / 'tools'))
from ard_shaders import inventory  # noqa: E402
import pipeline_list  # noqa: E402

STAGES = {'vs': 0, 'gs': 3, 'ps': 4, 'cs': 5}              # runtime/gfx.h GFX_STAGE_*
TEX = [None, '1d', '1darray', 'buffer', '2d', '2darray', '2dms', '2dmsarray', '3d', 'cube', 'cubearray']
FMT = [None, 'R8Unorm', 'R8Snorm', 'R8Uint', 'R8Sint', 'R16Float', 'R16Unorm', 'R16Snorm', 'R16Uint', 'R16Sint',
       'R32Float', 'R32Uint', 'R32Sint', 'R8G8Unorm', 'R8G8Snorm', 'R8G8Uint', 'R8G8Sint', 'R16G16Float', 'R16G16Unorm',
       'R16G16Snorm', 'R16G16Uint', 'R16G16Sint', 'R32G32Float', 'R32G32Uint', 'R32G32Sint', 'R8G8B8A8Unorm',
       'R8G8B8A8Snorm', 'R8G8B8A8Uint', 'R8G8B8A8Sint', 'R16G16B16A16Float', 'R16G16B16A16Unorm', 'R16G16B16A16Snorm',
       'R16G16B16A16Uint', 'R16G16B16A16Sint', 'R32G32B32A32Float', 'R32G32B32A32Uint', 'R32G32B32A32Sint',
       'R10G10B10A2Unorm', 'R10G10B10A2Uint', 'R11G11B10Float']   # gfx_shader.c fmt_names
TYPES = {'float': 0, 'sint': 1, 'uint': 2}
DEFAULT = {'tex': {str(slot): '2d' for slot in range(32)}}   # answers outside a shader's use mask are dropped
EXTRA_PRESETS = [
    {'tex': {str(slot): '2darray' for slot in range(32)}},
    {'tex': {str(slot): 'cube' for slot in range(32)}},
    {'tex': {str(slot): '3d' for slot in range(32)}},
    {'tex': {str(slot): '2d_depth' for slot in range(32)}},
]
CONTROL = 0x880
ANS_REC = 4 + 32 + 32 + 147 + 1
PLAYED = ROOT / 'tools' / 'data' / 'shader-variants-rfa-1.2.0.bin.gz'


def parse_list(text):
    """V rows as (key, deps); priority per shader key from the warm rows (variant names start with the key)."""
    variants, prio = [], {}

    def warm(key, flags):
        p = 0 if 't' in flags else 1
        prio[key] = min(prio.get(key, 2), p)

    for line in text.splitlines():
        f = line.split('\t')
        if f[0] == 'V' and len(f) == 3:
            variants.append((f[1], json.loads(f[2])))
        elif f[0] == 'S' and len(f) == 4:
            warm(f[1][:64], f[3])
        elif f[0] == 'C' and len(f) == 3:
            warm(f[1][:64], f[2])
        elif f[0] in ('R', 'B') and len(f) >= 3:
            names = bytes.fromhex(f[1]).split(b'\0')[:2]   # "<vs variant>\0<fs variant>\0" + a Metal descriptor
            for n in names:
                if len(n) >= 64:
                    warm(n[:64].decode('ascii', 'replace'), f[-1])
    return variants, prio


def answers(deps, stage, control):
    """GfxShaderAnswers in gfx_shader.c pack_answers layout (147 bytes) from the list's deps JSON."""
    tex, img, fmt, attr, fout = bytearray(32), bytearray(32), bytearray(32), bytearray(32), bytearray(8)
    for slot, t in deps.get('tex', {}).items():
        t = t.removesuffix('_depth')
        tex[int(slot)] = TEX.index('2d' if t == '*' else t)   # "*": any kind, translated as the plain 2D it stands for
    for slot, o in deps.get('img', {}).items():
        img[int(slot)] = TEX.index(o['type'])
        fmt[int(slot)] = FMT.index(o['fmt']) if o.get('fmt') in FMT else 0
    for loc, t in deps.get('attr', {}).items():
        attr[int(loc)] = TYPES[t]
    for idx, t in deps.get('fout', {}).items():
        fout[int(idx)] = TYPES[t]
    local = [0, 0, 0]   # vk_exec_draw.c answers_for: zero for graphics stages (they are in the input id)
    if stage == 3:      # geometry: the input primitive, GFX_TOPOLOGY_TRIANGLES unless a played variant says otherwise
        local = [4, 0, 0]
    if stage == 5:      # compute: the control section's local size, 0 read as 1
        local = [v or 1 for v in struct.unpack_from('<III', control, 0x748)]
    packed = bytes(tex + img + fmt + attr + fout) + struct.pack('<HHHIB', *local, 0, 0)
    assert len(packed) == 147
    return packed


def code_hash(stage, control, code, length, c1):
    """gfx_shader.c build_code_hash."""
    norm_ctl = bytearray(control[:0x848].ljust(CONTROL, b'\0'))
    for off in (0x6f8, 0x6fc, 0x70c, 0x714, 0x734, 0x7f9, 0x805, 0x806):
        norm_ctl[off] = 0
    norm_ctl[0x7d0:0x7e8] = b'\0' * 0x18
    return hashlib.sha256(struct.pack('<I', stage) + bytes(norm_ctl) + struct.pack('<Q', length) + code[:length] +
                          struct.pack('<I', len(c1)) + c1).digest()
    


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('build', type=Path, help='build directory holding xc3.exe (build\\v121)')
    ap.add_argument('--root', type=Path, help='folder with romfs/ and aoc/ (default build/extracted/upd)')
    ap.add_argument('--list', type=Path, help='a shader_list.tsv of variants to prepare as well')
    ap.add_argument('--no-run', action='store_true', help='write the seed files only')
    a = ap.parse_args()
    t0 = time.monotonic()
    variants, prio = parse_list(a.list.read_text(encoding='utf-8')) if a.list else ([], {})
    shaders, problems = inventory(a.root or ROOT / 'build' / 'extracted' / 'upd')
    if problems['undecoded'] or problems['damaged']:
        print(f'archive problems: {problems}', flush=True)
    t1 = time.monotonic()
    progs, recs, seen, skipped = {}, [], set(), {'not in this version': 0, 'stage': 0}
    listed = len(variants)
    variants += [(key, DEFAULT) for key in sorted(shaders)]
    for key, deps in variants:
        s = shaders.get(key)
        if not s:
            skipped['not in this version'] += 1
            continue
        stage = STAGES.get(s['stage'])
        if stage is None:
            skipped['stage'] += 1
            continue
        control, code = s['control'][:CONTROL], s['code']
        c1_off, length = struct.unpack_from('<II', control, 0x700)
        c1 = code[c1_off:length]
        if key not in progs:
            h = code_hash(stage, control, code, length, c1)
            progs[key] = (h, struct.pack('<III', stage, length, len(c1)) + h + control + code[:length] + c1)
        h = progs[key][0]
        packed = answers(deps, stage, control)
        if (h, packed) in seen:   # a list row of the default bind state
            continue
        seen.add((h, packed))
        rec = struct.pack('<I', stage) + h + bytes(32) + packed + bytes([prio.get(key, 2)])
        assert len(rec) == ANS_REC
        recs.append((prio.get(key, 2), rec))
    known = {h for h, _ in progs.values()}
    played = gzip.decompress(PLAYED.read_bytes()) if PLAYED.is_file() else b''
    n_played = 0
    for i in range(16, len(played) - ANS_REC + 1, ANS_REC):
        r = played[i:i + ANS_REC]
        h, packed = r[4:36], r[68:215]
        if h in known and (h, packed) not in seen:
            seen.add((h, packed))
            recs.append((0, r[:4] + h + bytes(32) + packed + bytes(1)))
            n_played += 1
    recs.sort(key=lambda r: r[0])   # stable: list order within a priority
    out = a.build.resolve()
    with open(out / 'seed-programs.bin', 'wb') as f:
        f.write(b'XC3SPRG\0' + struct.pack('<II', 1, 0))
        for _, body in progs.values():
            f.write(body)
    with open(out / 'seed-answers.bin', 'wb') as f:
        f.write(b'XC3SANS\0' + struct.pack('<II', 1, ANS_REC))
        for _, rec in recs:
            f.write(rec)
    by = [sum(1 for p, _ in recs if p == i) for i in range(3)]
    print(f'{listed} listed variants and {len(shaders)} default ones: {len(recs)} of {len(progs)} shaders '
          f'(priority t {by[0]}, warm {by[1]}, rest {by[2]}), {n_played} met in play, skipped {skipped}; inventory {t1 - t0:.1f} s, '
          f'seed written in {time.monotonic() - t0:.1f} s', flush=True)
    if a.no_run:
        return 0
    exe = out / ('xc3.exe' if os.name == 'nt' else 'xc3')
    r = subprocess.run([str(exe), '--prepare-shaders'], cwd=str(out))
    print(f'xc3.exe --prepare-shaders: rc={r.returncode}; total {time.monotonic() - t0:.1f} s')
    if not r.returncode:
        (out / 'seed-programs.bin').unlink()
        (out / 'seed-answers.bin').unlink()
        pipeline_list.install(out)   # the pipelines met in play, built by the first start's prewarm
    return r.returncode


if __name__ == '__main__':
    sys.exit(main())
