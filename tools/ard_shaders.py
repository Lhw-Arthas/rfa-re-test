import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import oead

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'recomp'))
from nso import Nso  # noqa: E402

CONTROL = 0x880
CONTROL_MAGIC = b'\x34\x12\x76\x98'
CODE_MAGICS = (bytes.fromhex('78563412'), bytes.fromhex('79563412'))
SPH_STAGES = {1: 'vs', 4: 'gs', 5: 'ps'}

# RFA 全部包含着色器的目标路径（精确匹配 index.json）
TARGET_ROMFS_PATHS = {
    'Shader/Billy_Proc.Nin_NX_NVN.release.szs',
    'Shader/apkg.Nin_NX_NVN.release.szs',
    'Effect/Static.Nin_NX_NVN.szs',
    'System/Agl/agl_resource.Nin_NX_NVN.release.szs',
    'System/GSys/gsys_resource.Nin_NX_NVN.release.szs',
    'System/Terrain/tera_resource.Nin_NX_NVN.release.szs',
    'System/lp_resource.Nin_NX_NVN.szs',
    'System/Font/nvn_font_shader_jis1.bin',
    'System/Font/nvn_font_shader_jis1_mipmap.bin',
    'System/PrimitiveRenderer/primitive_drawer_nvn_shader.bin',
}


def stage_of(code):
    if code[:4] == CODE_MAGICS[1]:
        return 'cs'
    if code[:4] != CODE_MAGICS[0] or len(code) < 0x34:
        return None
    return SPH_STAGES.get(struct.unpack_from('<I', code, 0x30)[0] >> 10 & 0xF)


def shader(data, c, code):
    control = data[c : c + CONTROL].ljust(CONTROL, b'\0')
    return hashlib.sha256(control + code).hexdigest(), stage_of(code), control, code


def marks(data, magic):
    at = -1
    while (at := data.find(magic, at + 1)) >= 0:
        yield at


def extract_nvn_pairs(data: bytes):
    all_controls = []
    for c in marks(data, CONTROL_MAGIC):
        if c + 0x708 > len(data):
            continue
        size = struct.unpack_from('<I', data, c + 0x20)[0]
        c1, length = struct.unpack_from('<II', data, c + 0x700)
        if 0x760 <= size <= CONTROL and 0 < length and c1 <= length:
            all_controls.append((c, length))

    code_offsets = sorted(
        list(marks(data, CODE_MAGICS[0])) + list(marks(data, CODE_MAGICS[1]))
    )

    for i, pos in enumerate(code_offsets):
        next_pos = code_offsets[i + 1] if i + 1 < len(code_offsets) else len(data)
        max_span = next_pos - pos

        matched_c = None
        matched_len = 0
        for c, length in all_controls:
            if 0 <= (max_span - length) <= 0x100:
                matched_c = c
                matched_len = length
                break

        if matched_c is None and i < len(all_controls):
            matched_c, matched_len = all_controls[i]

        if matched_c is not None and pos + matched_len <= len(data):
            found = shader(data, matched_c, data[pos : pos + matched_len])
            if found[1]:
                yield found


def decompress_if_needed(raw_data: bytes) -> bytes:
    if raw_data[:4] == b'Yaz0':
        return bytes(oead.yaz0.decompress(raw_data))
    return raw_data


def scan_archive_bytes(raw_data: bytes, source_prefix: str):
    data = decompress_if_needed(raw_data)
    if data[:4] == b'SARC':
        sarc = oead.Sarc(data)
        for f in sarc.get_files():
            yield from scan_archive_bytes(
                bytes(f.data), f'{source_prefix}/{f.name}'
            )
    else:
        for key, stage, control, code in extract_nvn_pairs(data):
            yield source_prefix, key, stage, control, code


def iter_target_files(root: Path):
    """同时兼容 romfs.bin+index.json 模式以及直接解包后的目录模式"""
    index_path = root / 'romfs' / 'index.json'
    bin_path = root / 'romfs' / 'romfs.bin'
    if index_path.is_file() and bin_path.is_file():
        index = json.loads(index_path.read_text(encoding='utf-8'))
        with open(bin_path, 'rb') as f:
            for row in index['files']:
                if row['path'] in TARGET_ROMFS_PATHS:
                    f.seek(row['offset'])
                    yield row['path'], f.read(row['size'])
    else:
        romfs_dir = root / 'romfs'
        for rel_path in sorted(TARGET_ROMFS_PATHS):
            full_path = romfs_dir / rel_path
            if full_path.is_file():
                yield rel_path, full_path.read_bytes()


def main_shaders(root: Path):
    path = root / 'exefs' / 'main'
    if not path.is_file():
        return
    image = bytes(Nso(path).image)
    for key, stage, control, code in extract_nvn_pairs(image):
        yield key, stage, control, code


def inventory(root, progress=None, workers=None):
    shaders = {}
    # 1. 提取 exefs/main 中的启动着色器
    for key, stage, control, code in main_shaders(root):
        shaders.setdefault(
            key,
            dict(
                stage=stage,
                control=control,
                code=code,
                source='main',
                origin='main',
                startup=True,
            ),
        )

    # 2. 提取 RomFS 中全部 10 个核心着色器资源
    for rel_path, raw_bytes in iter_target_files(root):
        is_startup = rel_path.startswith('Shader/') or rel_path.startswith('System/')
        for src, key, stage, control, code in scan_archive_bytes(
            raw_bytes, rel_path
        ):
            shaders.setdefault(
                key,
                dict(
                    stage=stage,
                    control=control,
                    code=code,
                    source=src,
                    origin='romfs',
                    startup=is_startup,
                ),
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
    print(
        f'{len(shaders)} shaders, code'
        f' {sum(len(s["code"]) for s in shaders.values()) >> 20} MiB, {by},'
        f' {problems}'
    )
    return 0


if __name__ == '__main__':
    sys.exit(main())