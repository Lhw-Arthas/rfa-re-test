"""Extract the game named in config.local.toml into build/ and verify it against known hashes.

Steps, each skipped when its verified output already exists:

1. ExeFS (code modules) of the base game and of the update.
2. Base RomFS, verified through all six IVFC levels.
3. Update RomFS: hactool merges the base Program NCA with the update's BKTR section.

Steps 1 and 3 run for every file in `input.updates`. Each update's version is identified by the SHA-256 of its `main`,
not by its file name. Output: build/extracted/v0/{exefs,romfs} and build/extracted/v<version>/{exefs,romfs}.

--base, --update, --keys and --work name the files and the output directory instead of the config (the installer
imports the functions instead). Runs under .venv-py314. Key values are read by the tools from the keys file and never
printed.
"""
import argparse
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import zipfile
from pathlib import Path, PurePosixPath

ROOT = Path(__file__).resolve().parent.parent
VENDOR = ROOT / 'tools' / 'vendor' / 'macnativegames'
# The vendored scripts import each other by bare module name, so their directory goes on the path before importing them.
sys.path.insert(0, str(VENDOR))
from extract_exefs import (common_tickets, container_entries, load_keys, nca_inventory,  # noqa: E402
                           read_nca_header, record_offset, require)
from package_select import program_nca  # noqa: E402
from extract_romfs import index_romfs  # noqa: E402
from extract_update_romfs import copy_range, hactool_prod_keys  # noqa: E402

DATA = ROOT / 'tools' / 'data'
EXEFS_CODE = ('main', 'sdk', 'subsdk0', 'rtld')

# 《健身环大冒险》适配：Switch 系统共享字体数据 NCA。Title ID 来自 pineapple-src 的
# ns/platform_service_manager.h（FontArchives）；0810=扩展，0811=标准，0812=韩文，
# 0813=繁体中文，0814=简体中文（同时含 org 与 ext 两个字库）。0815/0816 不是字体档案。
# 输出名同时用于 fonts/<name>.ttf（解密后的 TTF）和 shared-fonts/<序号>-<name>.bfttf（key=0 BFTTF，运行时直接读取）。
SHARED_FONTS = (
    ('standard', '0100000000000811', 'nintendo_udsg-r_std_003.bfttf'),
    ('chinese-simplified', '0100000000000814', 'nintendo_udsg-r_org_zh-cn_003.bfttf'),
    ('chinese-simplified-extension', '0100000000000814', 'nintendo_udsg-r_ext_zh-cn_003.bfttf'),
    ('chinese-traditional', '0100000000000813', 'nintendo_udjxh-db_zh-tw_003.bfttf'),
    ('korean', '0100000000000812', 'nintendo_udsg-r_ko_003.bfttf'),
    ('nintendo-extension', '0100000000000810', 'nintendo_ext_003.bfttf'),
)
SHARED_FONT_NAMES = tuple(name for name, _, _ in SHARED_FONTS)
SHARED_FONT_TITLES = tuple(sorted({title for _, title, _ in SHARED_FONTS}))
# runtime/ipc_pl.c 的 pl:u 后端按 SharedFontType 序号读取 shared-fonts/<序号>-<name>.bfttf，
# runtime/ov_system.c 的 nn::pl 覆盖也使用同一份共享内存；顺序必须与上面 SHARED_FONTS 一致
# （0=标准、1=简中、2=简中扩展、3=繁中、4=韩文、5=扩展）。
SHARED_FONT_BFTTF = tuple(f'{index}-{name}.bfttf' for index, (name, _, _) in enumerate(SHARED_FONTS))
BFTTF_MAGIC = 0x7f9a0218   # BFTTF 明文首字：密文首字 XOR 该值得到 32 位头密钥
LONG_HEX = re.compile(r'[0-9A-Fa-f]{32,}')
# hactool prints three RSA signature lines: the NCA's two and the ACID's in the NPDM. They say nothing about the data,
# and a clang build reads all three as (FAIL) on genuine files: the multiply assembly in the bundled mbedtls (bn_mul.h,
# MULADDC_STOP) declares no memory clobber, so RSA comes out wrong, and the Linux release builds hactool with clang.
# The IVFC levels and the image hash decide.
UNSIGNED = re.compile(r'\s*(?:Fixed-Key |NPDM )?Signature \(FAIL\)')
HACTOOL_ERROR = re.compile(r'\(FAIL\)|\(INVALID\)|Failed to|Error:')
# hactool lines of a hash check that failed: a RomFS level, a section's superblock or its hash table.
HACTOOL_HASH_FAIL = re.compile(r'^\s*(?:Level \d|Superblock Hash|Hash Table) \(FAIL\)', re.M)
# Errors of the vendored extractors (tools/vendor/macnativegames) that mean a game file's data does not match its own
# hashes or ends early: the file is damaged or was not copied completely. DAMAGE finds them in a script's log.
DAMAGE_TEXT = re.compile(r'hash mismatch|hash-table mismatch|FS header hash|IVFC level \d+ block \d+ failed|Truncated|'
                         r'out of bounds|Section bounds')
DAMAGE = re.compile(rf'^\w*Error: (.*(?:{DAMAGE_TEXT.pattern}).*)$', re.M)


class DamagedFile(ValueError):
    """A game file whose data fails its hash checks or ends early. path: that file; detail: the check that failed."""

    def __init__(self, path, detail):
        self.path, self.detail = Path(path), detail
        super().__init__(f'{self.path} is damaged or incomplete ({detail}). Copy that file again from its source '
                         f'(or dump it again) and retry.')


def say(message):
    print(message, flush=True)


def shown(path):
    """path relative to the repository when it is below it (log lines), else as given."""
    return path.relative_to(ROOT) if path.is_relative_to(ROOT) else path


def sha256(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def load_expected():
    versions = {}
    for path in sorted(DATA.glob('expected-v*.json')):
        data = json.loads(path.read_text())
        versions[data['display_version']] = data
    return versions


def version_dir(expected):
    return 'v0' if expected['version'] == 0 else 'v' + expected['display_version'].replace('.', '')


# The embeddable Python (a ._pth file) does not put a script's directory on sys.path, so a vendored script that imports
# its siblings fails when started by path. This stub adds the directory and tools/, then package_select.run() starts the
# script (a vendored one behind its combined-XCI base check).
RUN_SCRIPT = ('import os, sys; p = sys.argv[1]; sys.path.insert(0, os.path.dirname(p)); '
              f'sys.path.insert(0, {str(Path(__file__).resolve().parent)!r}); sys.argv = sys.argv[1:]; '
              'import package_select; package_select.run(p)')


def run_logged(command, log, source=None):
    """Run a vendored script with its output in log. source: the game file it reads; a failed hash check or a short
    read of that file raises DamagedFile."""
    args = [str(c) for c in command]
    env = dict(os.environ, PYTHONIOENCODING='utf-8')   # its messages may name non-ASCII paths
    with log.open('wb') as out:
        code = subprocess.run([args[0], '-c', RUN_SCRIPT, *args[1:]], stdout=out, stderr=subprocess.STDOUT,
                              env=env).returncode
    if code and source:
        damage = DAMAGE.search(log.read_text(encoding='utf-8', errors='replace'))
        if damage:
            raise DamagedFile(source, damage.group(1).strip())
    require(code == 0, f'{Path(command[1]).name} failed; see {shown(log)}')


def exefs_problems(exefs, expected):
    """Code modules must match byte for byte. main.npdm differs between dumps that a repacking tool re-signed."""
    problems = []
    for name in EXEFS_CODE:
        path = exefs / name
        if not path.is_file() or sha256(path) != expected['exefs_sha256'][name]:
            problems.append(name)
    return problems


def extract_exefs(game, keys, out, logs, *, update):
    exefs = out / 'exefs'
    if exefs.exists():
        shutil.rmtree(exefs)
    out.mkdir(parents=True, exist_ok=True)
    command = [sys.executable, VENDOR / 'extract_exefs.py', game, '--keys', keys, '--output', exefs]
    run_logged(command + (['--update'] if update else []), logs / f'extract_exefs-{out.name}.log', source=game)
    return exefs


def identify_update(exefs, versions):
    digest = sha256(exefs / 'main')
    for expected in versions.values():
        if expected['version'] and expected['exefs_sha256']['main'] == digest:
            return expected
    raise ValueError(f'Update main {digest[:16]}... matches no supported version ({", ".join(versions)})')


def report_npdm(exefs, expected):
    if sha256(exefs / 'main.npdm') != expected['exefs_sha256']['main.npdm']:
        say(f'  main.npdm differs from the reference {expected["display_version"]} dump; only the code modules are used')


def romfs_verified(romfs, expected):
    index = romfs / 'index.json'
    if not index.is_file() or not (romfs / 'romfs.bin').is_file():
        return False
    report = json.loads(index.read_text())
    return report.get('romfs_sha256') == expected['romfs']['sha256'] and report.get('romfs_size') == expected['romfs']['size']


def check_romfs(romfs, expected):
    report = json.loads((romfs / 'index.json').read_text())
    require(report['romfs_size'] == expected['romfs']['size'] and report['romfs_sha256'] == expected['romfs']['sha256'],
            f'RomFS does not match {expected["display_version"]}: size {report["romfs_size"]}, '
            f'sha256 {report["romfs_sha256"][:16]}...')
    say(f'  RomFS {expected["display_version"]}: {report["romfs_size"]:,} bytes, {len(report["files"]):,} files, hash matches')


def extract_base_romfs(out, keys, logs, base=None):
    romfs = out / 'romfs'
    if romfs.exists():
        shutil.rmtree(romfs)
    run_logged([sys.executable, VENDOR / 'extract_romfs.py', '--keys', keys,
                '--manifest', out / 'extraction-manifest.json', '--output', romfs], logs / 'extract_romfs-v0.log',
               source=base)


def program_ncas(base, update, keys_path):
    """(tickets, [(source, record, header)] of the base and the update Program NCA). Raises ValueError for a file
    that is no XC3 base game or update, or keys that cannot open it."""
    keys = load_keys(keys_path)
    tickets = {}
    inputs = []
    for source, is_update in ((base, False), (update, True)):
        with source.open('rb') as f:
            kind, entries = container_entries(f, source.stat().st_size)
            require(not is_update or kind == 'nsp', 'Update must be an NSP')
            for rights, key in common_tickets(f, entries).items():
                require(tickets.get(rights, key) == key, 'Conflicting common tickets')
                tickets[rights] = key
            record, header = program_nca(nca_inventory(f, entries, keys), update=is_update)
            rights = header[0x230:0x240]
            require(rights == bytes(16) or rights in tickets, 'Missing common ticket')
            inputs.append((source, record, header))
    return tickets, inputs


def merge_space(base, update, keys_path):
    """Bytes merge_update_romfs needs free next to its output, beyond the merged image itself: the two Program NCAs."""
    _, inputs = program_ncas(base, update, keys_path)
    return inputs[0][1]['size'] + inputs[1][1]['size']


MERGE_PHASES = {'copy': '  copying the base and update Program NCAs', 'merge': '  merging with hactool',
                'diagnose': '  a hash check failed: checking the base Program NCA alone',
                'index': '  hashing and indexing the merged image'}


def run_hactool(command, environment):
    """(exit code, stdout and stderr with long hex strings removed). hactool prints UTF-8 (its manifest)."""
    completed = subprocess.run(command, env=environment, capture_output=True, encoding='utf-8', errors='replace')
    return completed.returncode, LONG_HEX.sub('<hex removed>', completed.stdout + completed.stderr)


# ---- 安装器：从 Switch 固件提取 6 个系统共享字体 ------------------------------------------------
def _nca_header_bytes(raw, size, keys):
    """前 0xc00 字节解密为 NCA 头；不是 NCA、尺寸不符或 prod.keys 不对时返回 None。"""
    if len(raw) < 0xc00:
        return None
    try:
        return read_nca_header(io.BytesIO(raw), 0, size, keys)
    except ValueError:
        return None


def _firmware_nca_sources(firmware, keys, work, log):
    """扫描固件目录或 .zip，返回 {Title ID: NCA 路径}；只保留系统共享字体 data NCA。
    目录既支持解包固件（任意层级 .nca / 00），也支持模拟器的 registered/ 目录。"""
    wanted = set(SHARED_FONT_TITLES)
    found = {}

    if firmware.is_dir():
        root = firmware / 'registered' if (firmware / 'registered').is_dir() else firmware
        for path in sorted(root.rglob('*')):
            if not path.is_file() or (path.suffix.lower() != '.nca' and path.name != '00'):
                continue
            try:
                with path.open('rb') as f:
                    raw = f.read(0xc00)
                size = path.stat().st_size
                hdr = _nca_header_bytes(raw, size, keys)
                if not hdr or hdr[0x200:0x204] != b'NCA3':
                    continue
                title = f'{struct.unpack_from("<Q", hdr, 0x210)[0]:016x}'
                if hdr[0x205] == 4 and title in wanted:
                    if title in found:
                        log(f'字体: 固件里 {title} 出现多次，使用第一个')
                    else:
                        found[title] = path
            except (OSError, ValueError):
                continue
        return found

    if firmware.is_file() and zipfile.is_zipfile(firmware):
        nca_dir = work / 'nca'
        nca_dir.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(firmware) as zf:
            for info in zf.infolist():
                # zip 可能由 Windows 工具创建，成员名里带反斜杠；统一成 / 后再取文件名。
                member = info.filename.replace('\\', '/')
                base = PurePosixPath(member).name
                if info.is_dir() or (not member.lower().endswith('.nca') and base != '00'):
                    continue
                try:
                    with zf.open(info) as f:
                        raw = f.read(0xc00)
                    hdr = _nca_header_bytes(raw, info.file_size, keys)
                    if not hdr or hdr[0x200:0x204] != b'NCA3':
                        continue
                    title = f'{struct.unpack_from("<Q", hdr, 0x210)[0]:016x}'
                    if hdr[0x205] != 4 or title not in wanted:
                        continue
                    if title in found:
                        log(f'字体: 固件里 {title} 出现多次，使用第一个')
                        continue
                    dst = nca_dir / f'{title}.nca'
                    with zf.open(info) as src, dst.open('wb') as out:
                        shutil.copyfileobj(src, out, 8 << 20)
                    found[title] = dst
                except (OSError, ValueError):
                    continue
        return found
    raise ValueError(f'固件必须是目录或 .zip 文件：{firmware}')


def _bfttf_to_ttf(data, source):
    """BFTTF 是 8 字节加密头 + 与头密钥异或的 sfnt 负载。

    解密头得到 32 位密钥与负载长度，再按大端字密钥解密负载；返回游戏/运行时可直接使用的
    标准 TrueType/OpenType 字节。只解密头、原样保留负载会把密文当成 TTF，游戏读取会失败。
    """
    if len(data) < 12:
        raise ValueError(f'{source} 太短，不是 BFTTF 字体')
    magic, size = struct.unpack_from('>II', data, 0)
    key = magic ^ BFTTF_MAGIC
    decoded = size ^ key
    if decoded + 8 != len(data) or decoded < 12:
        raise ValueError(f'{source} 的 BFTTF 长度不匹配')
    key_bytes = key.to_bytes(4, 'big')
    ttf = bytes(b ^ key_bytes[i & 3] for i, b in enumerate(data[8:8 + decoded]))
    first = struct.unpack_from('>I', ttf, 0)[0]
    if first not in (0x00010000, 0x4f54544f):
        raise ValueError(f'{source} 的 BFTTF 负载不是 TrueType/OpenType')
    return ttf


def extract_shared_fonts(firmware, keys_path, hactool, output, work, log=say):
    """用 hactool 从固件提取 6 个系统共享字体，同时写出两份产物：

    - output/<name>.ttf：解密 8 字节 BFTTF 头和负载后的标准 TrueType/OpenType 字体；
    - output 同级的 shared-fonts/<序号>-<name>.bfttf：key=0 BFTTF（8 字节头 + 明文 TTF），
      runtime/ipc_pl.c 直接把该条目放进共享内存，Address=条目+8 即 TTF 起点。

    firmware: 解包固件目录或固件 .zip；keys_path: prod.keys；hactool: 随安装器分发的 hactool；
    output: 安装目录的 fonts/；work: 临时目录（失败时保留 logs/ 供诊断，调用方负责清理）。
    失败抛 ValueError（中文说明），成功返回 manifest 的 fonts 列表。"""
    firmware, keys_path, hactool = Path(firmware), Path(keys_path), Path(hactool)
    output, work = Path(output), Path(work)
    if not firmware.exists():
        raise ValueError(f'固件路径不存在：{firmware}')
    if not keys_path.is_file():
        raise ValueError(f'找不到 prod.keys：{keys_path}')
    if not hactool.is_file():
        raise ValueError(f'安装器目录里找不到 hactool：{hactool}')
    keys = load_keys(keys_path)
    if 'header_key' not in keys:
        raise ValueError('prod.keys 缺少 header_key，无法读取固件 NCA 头')
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    found = _firmware_nca_sources(firmware, keys, work, log)
    missing = sorted(set(SHARED_FONT_TITLES) - found.keys())
    if missing:
        raise ValueError('固件缺少共享字体 NCA：' + ', '.join(missing) +
                         '；请确认固件完整、prod.keys 与固件匹配，或留空跳过。')

    hactool_keys = work / 'hactool.keys'
    hactool_prod_keys(keys_path, hactool_keys)
    stage, logs = work / 'fonts', work / 'logs'
    stage.mkdir()
    logs.mkdir()
    stage_shared = work / 'shared-fonts'
    stage_shared.mkdir()

    romfs_cache = {}
    report = []
    for index, (name, title, bfttf_name) in enumerate(SHARED_FONTS):
        romfs = romfs_cache.get(title)
        if romfs is None:
            romfs = work / 'romfs' / title
            # 只建父目录：hactool 的 --romfsdir 会自己创建目标目录（与 tools/extract_xc3.py 的用法一致）。
            romfs.parent.mkdir(parents=True, exist_ok=True)
            command = [str(hactool), '-y', '--disablekeywarns', '--suppresskeys', '-k', str(hactool_keys),
                       f'--romfsdir={romfs}', str(found[title])]
            code, text = run_hactool(command, dict(os.environ))
            log_path = logs / f'{title}.log'
            log_path.write_text(text, encoding='utf-8')
            # 与 merge_romfs 相同的判定：签名行在 clang 版 hactool 里会误报 FAIL，先剔除；其余 FAIL/Error 才是真失败。
            checked = '\n'.join(line for line in text.splitlines() if not UNSIGNED.match(line))
            if code or HACTOOL_ERROR.search(checked) or not romfs.is_dir():
                raise ValueError(f'hactool 提取 {title} 失败（NCA 校验未通过），日志 {log_path}')
            romfs_cache[title] = romfs

        match = next(romfs.rglob(bfttf_name), None)
        if match is None:
            raise ValueError(f'{title} 的 RomFS 中找不到 {bfttf_name}')
        data = match.read_bytes()
        ttf = _bfttf_to_ttf(data, match)
        out = stage / f'{name}.ttf'
        out.write_bytes(ttf)
        # 运行时（runtime/ipc_pl.c）把字体放进共享内存时使用 key=0 的规范 BFTTF：
        # word0=0x7f9a0218，word1=明文长度，随后直接是明文 TTF。这样 ov_bfttf_size() 能正常
        # 解析，Address=条目+8 也正好是 TTF 起点，不需要游戏再做任何解密。
        shared = struct.pack('>II', BFTTF_MAGIC, len(ttf)) + ttf
        (stage_shared / f'{index}-{name}.bfttf').write_bytes(shared)
        report.append(dict(type=name, title_id=title, file=bfttf_name, ttf_bytes=len(ttf), ttf_sha256=sha256(out),
                           bfttf_bytes=len(shared), bfttf_sha256=hashlib.sha256(shared).hexdigest()))
        log(f'字体: {name}.ttf <- {title}/{bfttf_name} ({len(ttf)} bytes)')

    manifest = dict(format=2, firmware=str(firmware), fonts=report)
    (stage / 'manifest.json').write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + '\n',
                                         encoding='utf-8')
    # 两份产物都先写进 work，最后才替换安装目录，避免中途失败留下半套字体。
    for path in (output, output.parent / 'shared-fonts'):
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path)
        elif path.exists() or path.is_symlink():
            path.unlink()
    output.parent.mkdir(parents=True, exist_ok=True)
    shutil.move(str(stage), str(output))
    shutil.move(str(stage_shared), str(output.parent / 'shared-fonts'))
    hactool_keys.unlink(missing_ok=True)   # 临时 hactool key 副本不留在安装/临时目录
    return report


def damaged_merge_input(hactool, hactool_keys, environment, base, update, base_nca, log_path):
    """The DamagedFile for a merge whose hash checks failed. The merged RomFS mixes data of both files, so hactool
    verifies the base Program NCA alone: if it fails, the base game file is damaged, else the update file is. The
    output is appended to log_path."""
    code, log = run_hactool([str(hactool), '-y', '--disablekeywarns', '--suppresskeys', '-k', str(hactool_keys),
                             str(base_nca)], environment)
    with log_path.open('a', encoding='utf-8') as f:
        f.write(f'\n---- base Program NCA alone (exit code {code}) ----\n{log}')
    checked = '\n'.join(line for line in log.splitlines() if not UNSIGNED.match(line))
    if HACTOOL_HASH_FAIL.search(checked):
        return DamagedFile(base, f'its game data fails the hash check; see {shown(log_path)}')
    if all(re.search(rf'Level {i} \(GOOD\)', log) for i in range(6)):
        return DamagedFile(update, f'its game data fails the hash check; see {shown(log_path)}')
    return ValueError(f'the game data fails the hash check: the base game file {base} or the update file {update} is '
                      f'damaged or incomplete. Copy them again from their source and retry; see {shown(log_path)}')


def merge_update_romfs(base, update, keys_path, hactool, output, logs, phase=lambda name: say(MERGE_PHASES[name])):
    """extract_update_romfs.merge() without its Darwin-only bounded view of the base: the base Program NCA is copied out.

    Needs room for both Program NCAs (about 17 GB together) and the merged image (about 17 GB). phase(name) is called
    as each part of MERGE_PHASES starts.
    """
    if output.exists():
        shutil.rmtree(output)
    tickets, inputs = program_ncas(base, update, keys_path)
    sections = [i for i in range(4) if inputs[1][2][0x400 + i * 512 + 4] == 4]
    require(len(sections) == 1, 'Expected one BKTR section')
    need = inputs[0][1]['size'] + inputs[1][1]['size'] + 18 * (1 << 30)
    require(shutil.disk_usage(output.parent).free > need, f'Need {need / (1 << 30):.0f} GiB free in {output.parent}')
    log_path = logs / f'merge_romfs-{output.parent.name}.log'
    with tempfile.TemporaryDirectory(prefix='update-merge-', dir=output.parent) as tmp:
        tmp = Path(tmp)
        title_keys = tmp / 'title.keys'
        fd = os.open(title_keys, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, 'w') as f:
            for rights, key in tickets.items():
                f.write(f'{rights.hex()} = {key.hex()}\n')
        hactool_keys = tmp / 'hactool.keys'
        hactool_prod_keys(keys_path, hactool_keys)
        phase('copy')
        base_nca, update_nca = tmp / 'base.nca', tmp / 'update.nca'
        for (source, record, _), target in zip(inputs, (base_nca, update_nca)):
            try:
                copy_range(source, record_offset(record), record['size'], target)
            except ValueError as e:   # the file ends inside its Program NCA
                raise DamagedFile(source, str(e)) from None
        result = tmp / 'result'
        result.mkdir()
        phase('merge')
        command = [str(hactool), '-x', '-y', '--disablekeywarns', '--suppresskeys', '-k', str(hactool_keys),
                   f'--basenca={base_nca}', f'--section{sections[0]}={result / "romfs.bin"}', str(update_nca)]
        environment = dict(os.environ, MNG_TITLE_KEYS=str(title_keys))
        code, log = run_hactool(command, environment)
        log_path.write_text(log, encoding='utf-8')
        checked = '\n'.join(line for line in log.splitlines() if not UNSIGNED.match(line))
        if HACTOOL_HASH_FAIL.search(checked):
            phase('diagnose')
            raise damaged_merge_input(hactool, hactool_keys, environment, base, update, base_nca, log_path)
        require(code == 0 and not HACTOOL_ERROR.search(checked), f'hactool merge failed; see {shown(log_path)}')
        require(all(re.search(rf'Level {i} \(GOOD\)', log) for i in range(6)), 'hactool did not verify all six IVFC levels')
        image = result / 'romfs.bin'
        phase('index')
        files = index_romfs(image)
        report = dict(status='pass', romfs_size=image.stat().st_size, romfs_sha256=sha256(image), files=files,
                      integrity='BKTR merge; all six IVFC levels verified')
        (result / 'index.json').write_text(json.dumps(report, indent=2) + '\n')
        result.rename(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--config', type=Path, default=ROOT / 'config.local.toml')
    parser.add_argument('--hactool', type=Path,
                        default=ROOT / 'toolchain' / 'hactool' / ('hactool.exe' if os.name == 'nt' else 'hactool'))
    parser.add_argument('--base', type=Path, help='base game (default: input.base of the config)')
    parser.add_argument('--update', type=Path, action='append',
                        help='an update NSP, repeatable (default: input.updates of the config)')
    parser.add_argument('--keys', type=Path, help='prod.keys (default: input.keys of the config)')
    parser.add_argument('--work', type=Path, help='output directory with extracted/ and logs/ (default: work.dir of '
                                                  'the config, else build)')
    args = parser.parse_args()

    config = {}
    if not (args.base and args.keys and args.update and args.work):
        config = tomllib.loads(args.config.read_text(encoding='utf-8'))
    given = config.get('input', {})
    base, keys = args.base or Path(given['base']), args.keys or Path(given['keys'])
    updates = args.update or given.get('updates', [])
    work = args.work or ROOT / config.get('work', {}).get('dir', 'build')
    extracted, logs = work / 'extracted', work / 'logs'
    logs.mkdir(parents=True, exist_ok=True)
    versions = load_expected()
    v0 = versions['1.0.0']

    say('Base game')
    base_out = extracted / 'v0'
    if exefs_problems(base_out / 'exefs', v0):
        say('  extracting ExeFS')
        extract_exefs(base, keys, base_out, logs, update=False)
    problems = exefs_problems(base_out / 'exefs', v0)
    require(not problems, f'Base game is not XC3 1.0.0: {", ".join(problems)} differ')
    say('  ExeFS 1.0.0: main, sdk, subsdk0, rtld match')
    report_npdm(base_out / 'exefs', v0)
    if not romfs_verified(base_out / 'romfs', v0):
        say('  extracting RomFS (17 GB)')
        extract_base_romfs(base_out, keys, logs, base)
    check_romfs(base_out / 'romfs', v0)

    for update in updates:
        extract_update(base, Path(update), keys, args.hactool, extracted, logs, versions)


def extract_update(base, update, keys, hactool, extracted, logs, versions):
    say(f'Update {update.name}')
    staging = extracted / 'update-staging'
    known = [d for d in extracted.glob('v*') if d.name != 'v0' and (d / 'extraction-manifest.json').is_file()]
    current = next((d for d in known if json.loads((d / 'extraction-manifest.json').read_text())['source']
                    == str(update.resolve())), None)
    if current is None or not any(not exefs_problems(current / 'exefs', e) for e in versions.values() if e['version']):
        say('  extracting ExeFS')
        exefs = extract_exefs(update, keys, staging, logs, update=True)
        expected = identify_update(exefs, versions)
        current = extracted / version_dir(expected)
        if current.exists():
            shutil.rmtree(current)
        staging.rename(current)
    expected = identify_update(current / 'exefs', versions)
    problems = exefs_problems(current / 'exefs', expected)
    require(not problems, f'Update {expected["display_version"]}: {", ".join(problems)} differ')
    say(f'  ExeFS {expected["display_version"]}: main, sdk, subsdk0, rtld match')
    report_npdm(current / 'exefs', expected)
    if not romfs_verified(current / 'romfs', expected):
        say('  merging RomFS with the update')
        merge_update_romfs(base, update, keys, hactool, current / 'romfs', logs)
    check_romfs(current / 'romfs', expected)


if __name__ == '__main__':
    try:
        main()
    except ValueError as error:
        sys.exit(f'error: {error}')
