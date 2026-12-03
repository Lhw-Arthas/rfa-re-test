from concurrent.futures import ProcessPoolExecutor, ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import struct
import sys

try:
    from compression import zstd as _zstd
except Exception:
    try:
        import zstandard as _zstd
    except Exception:
        _zstd = None

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'recomp'))
from nso import Nso  # noqa: E402

CONTROL = 0x880
CONTROL_MAGIC = b'\x34\x12\x76\x98'
CODE_MAGICS = (bytes.fromhex('78563412'), bytes.fromhex('79563412'))
SPH_STAGES = {1: 'vs', 4: 'gs', 5: 'ps'}

SKIP_EXTS = {
    '.webm', '.mp4', '.bfstm', '.bwav', '.bfsar', '.bars',
    '.txt', '.json', '.xml', '.csv', '.png', '.jpg', '.ttf', '.otf',
    '.bntx', '.bflan', '.bfevfl', '.byml', '.bgyml', '.ainb', '.asb',
    '.hksc', '.hkrb', '.kcol', '.bflyt', '.bflim', '.bnvib',
}

INCLUDE_DIRS = ('Model/', 'Effect/', 'System/', 'Shader/', 'Layout/')

def yaz0_decompress(data: bytes) -> bytes:
    if data[:4] != b'Yaz0':
        return data
    uncompressed_size = struct.unpack_from('>I', data, 4)[0]
    out = bytearray(uncompressed_size)
    src, dst, code_byte, valid_bits, n = 16, 0, 0, 0, len(data)
    while dst < uncompressed_size and src < n:
        if valid_bits == 0:
            code_byte = data[src]
            src += 1
            valid_bits = 8
        if code_byte & 0x80:
            out[dst] = data[src]
            dst += 1
            src += 1
        else:
            b1, b2 = data[src], data[src + 1]
            src += 2
            dist = ((b1 & 0x0F) << 8) | b2
            copy_src = dst - (dist + 1)
            num_bytes = (data[src] + 0x12) if (b1 >> 4) == 0 else ((b1 >> 4) + 2)
            if (b1 >> 4) == 0:
                src += 1
            end_dst = min(dst + num_bytes, uncompressed_size)
            actual = end_dst - dst
            if dist + 1 >= actual:
                out[dst:end_dst] = out[copy_src : copy_src + actual]
                dst = end_dst
            else:
                while dst < end_dst:
                    out[dst] = out[copy_src]
                    dst += 1
                    copy_src += 1
        code_byte <<= 1
        valid_bits -= 1
    return bytes(out)


def decompress_any(data: bytes) -> bytes:
    if data[:4] == b'Yaz0':
        return yaz0_decompress(data)
    if data[:4] == b'\x28\xb5\x2f\xfd' and _zstd is not None:
        return _zstd.decompress(data)
    return data


def parse_sarc(data: bytes):
    if data[:4] != b'SARC' or len(data) < 0x20:
        return
    header_len, bom = struct.unpack_from('<HH', data, 4)
    endian = '<' if bom == 0xFEFF else '>'
    data_offset = struct.unpack_from(endian + 'I', data, 0x0C)[0]
    sfat_offset = header_len
    if data[sfat_offset : sfat_offset + 4] != b'SFAT':
        return
    sfat_header_len, node_count = struct.unpack_from(endian + 'HH', data, sfat_offset + 4)
    sfnt_offset = sfat_offset + sfat_header_len + node_count * 0x10
    if sfnt_offset + 8 > len(data):
        return
    str_base = sfnt_offset + 8
    for i in range(node_count):
        entry_off = sfat_offset + sfat_header_len + i * 0x10
        if entry_off + 16 > len(data):
            break
        name_flags, start_off, end_off = struct.unpack_from(endian + 'III', data, entry_off + 4)
        if name_flags & 0x01000000:
            str_off = str_base + (name_flags & 0x00FFFFFF) * 4
            str_end = data.find(b'\0', str_off)
            name = data[str_off:str_end].decode('utf-8', errors='replace') if str_end >= 0 else f'file_{i:04d}.bin'
        else:
            name = f'file_{i:04d}.bin'
        yield name, data[data_offset + start_off : data_offset + end_off]


def stage_of(code: bytes):
    if code[:4] == CODE_MAGICS[1]:
        return 'cs'
    if code[:4] != CODE_MAGICS[0] or len(code) < 0x34:
        return None
    return SPH_STAGES.get((struct.unpack_from('<I', code, 0x30)[0] >> 10) & 0xF)


def make_shader(data: bytes, ctl_off: int, code: bytes):
    control = data[ctl_off : ctl_off + CONTROL].ljust(CONTROL, b'\0')
    st = stage_of(code)
    if not st:
        return None
    key = hashlib.sha256(control + code).hexdigest()
    return key, st, control, code


def extract_bnsh_shaders(data: bytes):
    n = len(data)
    at = -1
    while (at := data.find(b'BNSH', at + 1)) >= 0:
        if at + 0x40 > n or struct.unpack_from('<H', data, at + 0x0C)[0] != 0xFEFF:
            continue
        grsc = at + struct.unpack_from('<H', data, at + 0x16)[0]
        if grsc + 0x30 > n or data[grsc : grsc + 4] != b'grsc':
            continue
        var_count = struct.unpack_from('<I', data, grsc + 0x1C)[0]
        var_arr = at + struct.unpack_from('<Q', data, grsc + 0x20)[0]
        if var_count == 0 or var_count > 100000 or var_arr + var_count * 0x40 > n:
            continue
        for v in range(var_count):
            prog_rel = struct.unpack_from('<Q', data, var_arr + v * 0x40 + 0x10)[0]
            prog = at + prog_rel
            if prog == at or prog + 0x40 > n:
                continue
            for s_idx in range(6):
                stage_rel = struct.unpack_from('<Q', data, prog + 0x08 + s_idx * 8)[0]
                if not stage_rel:
                    continue
                st_off = at + stage_rel
                if st_off + 0x20 > n:
                    continue
                ctl_rel, code_rel = struct.unpack_from('<QQ', data, st_off + 0x08)
                code_size, ctl_size = struct.unpack_from('<II', data, st_off + 0x18)
                ctl_off, code_off = at + ctl_rel, at + code_rel
                if (
                    ctl_rel and code_rel and 0x760 <= ctl_size <= CONTROL and code_size > 0
                    and ctl_off + ctl_size <= n and code_off + code_size <= n
                    and data[ctl_off : ctl_off + 4] == CONTROL_MAGIC
                ):
                    res = make_shader(data, ctl_off, data[code_off : code_off + code_size])
                    if res:
                        yield res


def marks(data: bytes, magic: bytes):
    at = -1
    while (at := data.find(magic, at + 1)) >= 0:
        yield at


def extract_nvn_pairs(data: bytes):
    bnsh_results = list(extract_bnsh_shaders(data))
    if bnsh_results:
        yield from bnsh_results
        return
    n = len(data)
    all_controls = []
    for c in marks(data, CONTROL_MAGIC):
        if c + 0x708 > n:
            continue
        size = struct.unpack_from('<I', data, c + 0x20)[0]
        c1, length = struct.unpack_from('<II', data, c + 0x700)
        if 0x760 <= size <= CONTROL and 0 < length and c1 <= length:
            all_controls.append((c, size, length))
    gfx_codes = list(marks(data, CODE_MAGICS[0]))
    all_codes = sorted(gfx_codes + list(marks(data, CODE_MAGICS[1])))
    if all_controls and len(all_controls) == len(all_codes):
        for (c, size, length), pos in zip(all_controls, all_codes):
            if pos + length <= n:
                res = make_shader(data, c, data[pos : pos + length])
                if res:
                    yield res
        return
    if all_controls and len(all_controls) == len(gfx_codes):
        for (c, size, length), pos in zip(all_controls, gfx_codes):
            if pos + length <= n:
                res = make_shader(data, c, data[pos : pos + length])
                if res:
                    yield res
        return
    code_idx, num_codes = 0, len(all_codes)
    for c, size, length in all_controls:
        while code_idx < num_codes:
            pos = all_codes[code_idx]
            next_pos = all_codes[code_idx + 1] if code_idx + 1 < num_codes else n
            code_idx += 1
            if 0 <= (next_pos - pos - length) <= 0x800 and pos + length <= n:
                res = make_shader(data, c, data[pos : pos + length])
                if res:
                    yield res
                break


def scan_archive_bytes(raw_data: bytes, source_prefix: str, seen_blobs=None):
    data = decompress_any(raw_data)
    if data[:4] == b'SARC':
        for name, file_data in parse_sarc(data):
            if Path(name).suffix.lower() in SKIP_EXTS:
                continue
            yield from scan_archive_bytes(file_data, f'{source_prefix}/{name}', seen_blobs)
    else:
        if seen_blobs is not None:
            sig = hashlib.blake2b(data, digest_size=16).digest()
            if sig in seen_blobs:
                return
            seen_blobs.add(sig)
        for key, stage, control, code in extract_nvn_pairs(data):
            yield source_prefix, key, stage, control, code


def should_scan(rel_path: str) -> bool:
    if not rel_path.startswith(INCLUDE_DIRS):
        return False
    return Path(rel_path).suffix.lower() not in SKIP_EXTS


def iter_target_files(root: Path):
    index_path = root / 'romfs' / 'index.json'
    bin_path = root / 'romfs' / 'romfs.bin'
    if index_path.is_file() and bin_path.is_file():
        index = json.loads(index_path.read_text(encoding='utf-8'))
        with open(bin_path, 'rb') as f:
            for row in index['files']:
                if should_scan(row['path']):
                    f.seek(row['offset'])
                    yield row['path'], f.read(row['size'])
    else:
        romfs_dir = root / 'romfs'
        if romfs_dir.is_dir():
            for full_path in sorted(romfs_dir.rglob('*')):
                if full_path.is_file():
                    rel_path = full_path.relative_to(romfs_dir).as_posix()
                    if should_scan(rel_path):
                        yield rel_path, full_path.read_bytes()


def main_shaders(root: Path):
    path = root / 'exefs' / 'main'
    if not path.is_file():
        return
    image = bytes(Nso(path).image)
    for key, stage, control, code in extract_nvn_pairs(image):
        yield key, stage, control, code


def _scan_batch(items):
    local_seen = set()
    found = {}
    for rel_path, raw_bytes in items:
        is_startup = rel_path.startswith('Shader/') or rel_path.startswith('System/')
        for src, key, stage, control, code in scan_archive_bytes(raw_bytes, rel_path, local_seen):
            if key not in found:
                found[key] = (stage, control, code, src, is_startup)
    return found


def inventory(root, progress=None, workers=None):
    shaders = {}
    for key, stage, control, code in main_shaders(root):
        shaders.setdefault(
            key, dict(stage=stage, control=control, code=code, source='main', origin='main', startup=True)
        )

    seen_raw = set()
    batches, cur, cur_bytes = [], [], 0
    for rel_path, raw_bytes in iter_target_files(root):
        sig = hashlib.blake2b(raw_bytes, digest_size=16).digest()
        if sig in seen_raw:
            continue
        seen_raw.add(sig)
        cur.append((rel_path, raw_bytes))
        cur_bytes += len(raw_bytes)
        if cur_bytes >= 16 * 1024 * 1024 or len(cur) >= 64:
            batches.append(cur)
            cur, cur_bytes = [], 0
    if cur:
        batches.append(cur)

    max_workers = workers or min(16, os.cpu_count() or 4)
    main_file = getattr(sys.modules.get('__main__'), '__file__', None)
    can_mp = bool(main_file) and not main_file.startswith('<')
    pool_cls = ProcessPoolExecutor if can_mp else ThreadPoolExecutor
    with pool_cls(max_workers=max_workers) as pool:
        for part in pool.map(_scan_batch, batches):
            for key, (stage, control, code, src, is_startup) in part.items():
                shaders.setdefault(
                    key, dict(stage=stage, control=control, code=code, source=src, origin='romfs', startup=is_startup)
                )

    if progress:
        progress(len(shaders), len(shaders))
    return shaders, dict(undecoded=0, damaged=0)    


def main():
    root = Path(sys.argv[1])
    shaders, problems = inventory(root)
    by = {}
    for s in shaders.values():
        by[s['source']] = by.get(s['source'], 0) + 1
    print(f'{len(shaders)} shaders, code {sum(len(s["code"]) for s in shaders.values()) >> 20} MiB, {len(by)} sources, {problems}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
    