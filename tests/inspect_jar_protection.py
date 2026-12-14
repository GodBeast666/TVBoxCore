"""Report container, DEX and loader evidence without executing a JAR."""

import argparse
import hashlib
import io
import json
import math
import re
import struct
import sys
import zipfile
import zlib
from collections import Counter
from pathlib import Path

from source_cancellation import current_check


DEX_MAGIC = re.compile(rb'dex\n([0-9]{3})\x00')
DEX_ENTRY = re.compile(r'classes(?:[0-9]+)?\.dex')
DEX_VERSIONS = {35, 37, 38, 39, 40}
MAX_CARRIER = 100 * 1024 * 1024
MAX_DEX_TOTAL = 128 * 1024 * 1024
MAX_STRINGS = 200_000
MAX_METHODS = 200_000
SAMPLE_BYTES = 64 * 1024
MAX_ASSETS = 64
LOADER_TYPES = {b'Ldalvik/system/' + name + b';' for name in (
    b'DexClassLoader', b'InMemoryDexClassLoader', b'PathClassLoader',
)}
METHOD_SIGNALS = {
    (b'Ljava/lang/ClassLoader;', b'defineClass'): 'loader',
    (b'Ldalvik/system/DexFile;', b'loadDex'): 'loader',
    (b'Ljava/lang/reflect/Method;', b'invoke'): 'reflection',
    (b'Ljavax/crypto/Cipher;', b'getInstance'): 'crypto',
    (b'Ljavax/crypto/Cipher;', b'doFinal'): 'crypto',
    (b'Ljava/util/zip/Inflater;', b'inflate'): 'compression',
    (b'Landroid/util/Base64;', b'decode'): 'base64',
    (b'Ljava/util/Base64$Decoder;', b'decode'): 'base64',
    (b'Ljava/lang/System;', b'loadLibrary'): 'native_load',
    (b'Ljava/lang/System;', b'load'): 'native_load',
    (b'Ljava/lang/Runtime;', b'loadLibrary'): 'native_load',
    (b'Ljava/lang/Runtime;', b'load'): 'native_load',
}
TEXT_MARKERS = {
    'url': re.compile(rb'https?://', re.IGNORECASE),
    'identifier': re.compile(rb'\A(?:L)?(?:com|org|java|android)/|\A(?:get|set)[A-Z]'),
    'spider': re.compile(rb'csp_|Spider|vod_'),
}


def entropy(counts):
    total = sum(counts.values())
    return round(-sum((n / total) * math.log2(n / total) for n in counts.values()), 3) if total else None


def byte_profile(data):
    sample = data[:SAMPLE_BYTES]
    return {'sample_bytes': len(sample), 'entropy': entropy(Counter(sample)),
            'aligned_16': bool(data) and len(data) % 16 == 0,
            'aligned_32': bool(data) and len(data) % 32 == 0}


def table(data, header_offset, width):
    size, offset = struct.unpack_from('<II', data, header_offset)
    if size and (offset < 0x70 or offset % 4 or offset > len(data) or size > (len(data) - offset) // width):
        raise ValueError('索引表超出 DEX 边界')
    return size, offset


def read_dex_string(data, offset, limit):
    if offset < 0x70 or offset >= len(data):
        return None
    # Skip the UTF-16 length encoded as ULEB128. Count only the encoded text bytes.
    for index in range(offset, min(offset + 5, len(data))):
        if not data[index] & 0x80:
            if index == offset + 4 and data[index] > 0x0f:
                return None
            start = index + 1
            end = data.find(b'\0', start, min(start + limit + 1, len(data)))
            return data[start:end] if end != -1 else None
    return None


def dex_evidence(data, asset_names):
    string_count, string_offset = table(data, 0x38, 4)
    type_count, type_offset = table(data, 0x40, 4)
    method_count, method_offset = table(data, 0x58, 8)
    class_count, class_offset = table(data, 0x60, 32)
    if type_count > 65535 or class_count > type_count:
        raise ValueError('类型或类定义数量超出 DEX 索引范围')

    def string(index, limit=1024):
        if index >= string_count:
            return None
        (offset,) = struct.unpack_from('<I', data, string_offset + 4 * index)
        return read_dex_string(data, offset, limit)

    def descriptor(index):
        if index >= type_count:
            return None
        (string_index,) = struct.unpack_from('<I', data, type_offset + 4 * index)
        return string(string_index)

    counts, markers, asset_refs = Counter(), Counter(), set()
    assets = {name.encode('utf-8'): name for name in asset_names}
    assets.update({name.removeprefix('assets/').encode('utf-8'): name for name in asset_names})
    string_budget = 8 * 1024 * 1024
    unreadable, strings_scanned = 0, 0
    check = current_check()
    for index in range(min(string_count, MAX_STRINGS)):
        if check is not None and index % 256 == 0:
            check()
        value = string(index, SAMPLE_BYTES)
        strings_scanned += 1
        if value is None:
            unreadable += 1
            continue
        sample = value[:string_budget]
        counts.update(sample)
        markers.update(name for name, regex in TEXT_MARKERS.items() if regex.search(sample))
        if value in assets:
            asset_refs.add(assets[value])
        string_budget -= len(sample)
        if not string_budget:
            break
    total = sum(counts.values())
    types = []
    for index in range(type_count):
        if check is not None and index % 256 == 0:
            check()
        types.append(descriptor(index))
    signals = {'loader': {name.decode() for name in LOADER_TYPES.intersection(types)}}
    for index in range(min(method_count, MAX_METHODS)):
        if check is not None and index % 256 == 0:
            check()
        owner_index, _, name_index = struct.unpack_from('<HHI', data, method_offset + 8 * index)
        owner = types[owner_index] if owner_index < type_count else None
        name = string(name_index)
        group = METHOD_SIGNALS.get((owner, name))
        if group:
            signals.setdefault(group, set()).add(f'{owner.decode()}->{name.decode()}')
    guard_classes = set()
    native_bridges = set()
    for index in range(min(class_count, type_count)):
        if check is not None and index % 256 == 0:
            check()
        (type_index,) = struct.unpack_from('<I', data, class_offset + 32 * index)
        name = types[type_index] if type_index < type_count else None
        if name and name.endswith((b'Guard;', b'Amns;')):
            guard_classes.add(name.decode('utf-8', errors='replace'))
        if name and name.endswith(b'/DexNative;'):
            native_bridges.add(name.decode('utf-8', errors='replace'))
    return {
        'strings': {'total': string_count, 'scanned': strings_scanned, 'bytes': total,
                    'unreadable_or_over_limit': unreadable,
                    'complete': strings_scanned == string_count and unreadable == 0 and string_budget > 0,
                    'ascii_printable_ratio': round(sum(counts[b] for b in range(32, 127)) / total, 4) if total else None,
                    'byte_entropy': entropy(counts), 'marker_hits': dict(markers)},
        'method_references': method_count, 'method_scan_complete': method_count <= MAX_METHODS,
        'class_definitions': class_count, 'guard_class_count': len(guard_classes),
        'guard_class_examples': sorted(guard_classes)[:8], 'native_bridge_classes': sorted(native_bridges),
        'asset_references': sorted(asset_refs),
        'signals': {key: sorted(names) for key, names in signals.items() if names},
    }


def inspect_dex(name, data, asset_names):
    result = {'name': name, 'bytes': len(data)}
    magic = DEX_MAGIC.match(data)
    if not magic:
        return {**result, 'status': 'unrecognized_dex_magic', **byte_profile(data)}
    version = int(magic[1])
    result['version'] = version
    if version not in DEX_VERSIONS:
        return {**result, 'status': 'dex_container_041' if version == 41 else 'unsupported_dex_version'}
    if len(data) < 0x70:
        return {**result, 'status': 'truncated_dex_header'}
    size, header, endian = struct.unpack_from('<III', data, 0x20)
    result.update(file_size=size, header_size=header, endian_tag=f'{endian:08x}')
    if endian != 0x12345678:
        return {**result, 'status': 'unsupported_endian' if endian == 0x78563412 else 'invalid_endian'}
    if header != 0x70 or size != len(data):
        return {**result, 'status': 'invalid_dex_size'}
    view = memoryview(data)
    result.update(adler32_match=struct.unpack_from('<I', data, 8)[0] == zlib.adler32(view[12:]),
                  sha1_match=data[12:32] == hashlib.sha1(view[32:], usedforsecurity=False).digest())
    try:
        result.update(dex_evidence(data, asset_names))
    except ValueError as error:
        return {**result, 'status': 'invalid_dex_tables', 'reason': str(error)}
    result['status'] = 'readable' if result['adler32_match'] and result['sha1_match'] else 'integrity_mismatch'
    return result


def read_zip_sample(archive, entry, length):
    if entry.flag_bits & 1:
        return b'', 'zip_encrypted'
    try:
        with archive.open(entry) as stream:
            return stream.read(length), None
    except (zipfile.BadZipFile, EOFError, RuntimeError, OSError, NotImplementedError, zlib.error):
        return b'', 'zip_entry_unreadable'


def native_evidence(name, data):
    result = {'name': name, 'format': 'unknown'}
    if len(data) >= 20 and data.startswith(b'\x7fELF') and data[4] in (1, 2) and data[5] in (1, 2):
        machine = int.from_bytes(data[18:20], 'little' if data[5] == 1 else 'big')
        result.update(format='ELF', bits=32 if data[4] == 1 else 64,
                      machine={3: 'x86', 40: 'ARM', 62: 'x64', 183: 'AArch64', 243: 'RISC-V'}.get(machine, machine))
    return result


def inspect_zip(archive):
    entries = [entry for entry in archive.infolist() if not entry.is_dir()]
    assets = [entry for entry in entries if entry.filename.startswith('assets/')]
    asset_names = [entry.filename for entry in assets]
    dex, native, resources = [], [], []
    budget = MAX_DEX_TOTAL
    check = current_check()
    for index, entry in enumerate(entries):
        if check is not None and index % 256 == 0:
            check()
        if entry.filename.lower().endswith('.dex'):
            if entry.file_size > budget:
                dex.append({'name': entry.filename, 'bytes': entry.file_size, 'status': 'scan_limit'})
                continue
            data, reason = read_zip_sample(archive, entry, entry.file_size + 1)
            budget -= len(data)
            dex.append({'name': entry.filename, 'bytes': entry.file_size, 'status': reason} if reason else
                       inspect_dex(entry.filename, data, asset_names))
        elif entry.filename.lower().endswith('.so'):
            sample, reason = read_zip_sample(archive, entry, 64)
            native.append({**native_evidence(entry.filename, sample), **({'status': reason} if reason else {})})
    candidates = [entry for entry in assets if not entry.filename.lower().endswith(('.so', '.dex'))]
    candidates.sort(key=lambda entry: not entry.filename.lower().endswith(('.guard', '.bin', '.dat', '.pak')))
    for entry in candidates[:MAX_ASSETS]:
        if check is not None:
            check()
        sample, reason = read_zip_sample(archive, entry, SAMPLE_BYTES)
        profile = byte_profile(sample)
        resources.append({'name': entry.filename, 'bytes': entry.file_size, 'sample_bytes': len(sample),
                          'entropy': profile['entropy'], 'aligned_16': bool(entry.file_size) and entry.file_size % 16 == 0,
                          'aligned_32': bool(entry.file_size) and entry.file_size % 32 == 0,
                          **({'status': reason} if reason else {})})
    return {'container': 'zip', 'entries': len(entries),
            'zip_encrypted_entries': sum(bool(entry.flag_bits & 1) for entry in entries),
            'class_entries': sum(entry.filename.endswith('.class') for entry in entries),
            'dex': dex, 'native': native, 'assets': resources,
            'guard_assets': [entry.filename for entry in entries if entry.filename.lower().endswith('.guard')],
            'asset_scan_complete': len(candidates) <= MAX_ASSETS}


def recommendation(report):
    dex = report.get('dex', [])
    signals = {group for item in dex for group in item.get('signals', {})}
    has_bridge = any(item.get('native_bridge_classes') or item.get('guard_class_count') for item in dex)
    plausible_asset = any(item['sample_bytes'] >= 256 and item['entropy'] >= 7.5
                          for item in report.get('assets', []))
    if report['container'] not in ('zip', 'raw_dex'):
        return '核对原始下载与文件格式'
    if report.get('zip_encrypted_entries'):
        return '核对 ZIP 加密条目及来源'
    if dex and any(item['status'] != 'readable' for item in dex):
        return '逐个核对异常 DEX 的版本、完整性与来源'
    if report.get('guard_assets') and report.get('native') and has_bridge:
        return '原生加固结构明确，核对实际 Spider 实现及匹配的 DEX'
    if 'loader' in signals and plausible_asset:
        return '存在动态加载与高熵资源线索，核对实际加载行为'
    if 'loader' in signals or 'native_load' in signals or report.get('native'):
        return '核对加载器或原生依赖，按入口类验证'
    if any(item.get('strings', {}).get('bytes', 0) >= 256 and item['strings']['ascii_printable_ratio'] < 0.3
           for item in dex):
        return '字符串 ASCII 占比较低，结合多语言内容核查'
    if dex:
        return '按可读 DEX 路径验证入口类与运行时行为'
    if report.get('class_entries'):
        return '走 class JAR 兼容性检查'
    return '核对 JAR 内容与入口配置'


def inspect_carrier(data, *, verified_sha256=None):
    if data.startswith(b'dex\n'):
        report = {'container': 'raw_dex', 'dex': [inspect_dex('classes.dex', data, [])]}
    else:
        try:
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                report = inspect_zip(archive)
        except (zipfile.BadZipFile, NotImplementedError, UnicodeError, ValueError):
            report = {'container': 'invalid_zip' if data.startswith(b'PK') else 'unrecognized',
                      **byte_profile(data)}
    report.update(bytes=len(data), sha256=verified_sha256 or hashlib.sha256(data).hexdigest())
    report['recommendation'] = recommendation(report)
    return report


def carrier_format(report):
    if report['container'] == 'raw_dex':
        return 'DEX', ['classes.dex']
    if report['container'] != 'zip':
        return '未知载体', []
    entries = [item['name'] for item in report['dex'] if DEX_ENTRY.fullmatch(item['name'])]
    if entries:
        return 'DEX JAR', entries
    return ('class JAR' if report['class_entries'] else 'ZIP（无可识别字节码）'), []


def markdown_row(label, report):
    def cell(value):
        return str(value).replace('|', '\|').replace('\r', ' ').replace('\n', ' ')

    dex = report.get('dex', [])
    dex_text = ', '.join(f"{item['name']} {item['status']}" for item in dex) or '—'
    strings = ', '.join(f"ASCII {item['strings']['ascii_printable_ratio']:.1%}, H={item['strings']['byte_entropy']}"
                        for item in dex if item.get('strings', {}).get('bytes')) or '—'
    signals = sorted({group for item in dex for group in item.get('signals', {})})
    native = ', '.join(str(item.get('machine', item['format'])) for item in report.get('native', [])) or '—'
    encrypted = report.get('zip_encrypted_entries')
    container = report['container'] + (f' / {encrypted} 个加密条目' if encrypted is not None else '')
    values = (label, container, dex_text, strings, ', '.join(signals) or '—', native, report['recommendation'])
    return '| ' + ' | '.join(map(cell, values)) + ' |'


def main():
    sys.stdout.reconfigure(errors='backslashreplace')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('paths', type=Path, nargs='+', help='本地 JAR、DEX 或目录，目录递归扫描')
    parser.add_argument('--json', action='store_true', help='输出完整结构化证据')
    args = parser.parse_args()
    scans, errors, by_hash = [], [], {}
    for input_path in args.paths:
        files = (sorted(path for path in input_path.rglob('*') if path.is_file() and
                        path.suffix.lower() in ('.jar', '.dex', '.apk', '.zip')) if input_path.is_dir() else [input_path])
        for path in files:
            try:
                with path.open('rb') as source:
                    data = source.read(MAX_CARRIER + 1)
                if len(data) > MAX_CARRIER:
                    raise ValueError('载体超过 100 MiB 扫描上限')
            except (OSError, ValueError) as error:
                errors.append({'path': str(path), 'error': str(error)})
                continue
            key = hashlib.sha256(data).digest()
            if key not in by_hash:
                by_hash[key] = {'paths': [], **inspect_carrier(data)}
                scans.append(by_hash[key])
            by_hash[key]['paths'].append(str(path))
    if args.json:
        print(json.dumps({'carriers': scans, 'errors': errors}, ensure_ascii=False, indent=2))
    else:
        print('| 文件 | 容器 | DEX | 字符串 | 加载信号 | Native | 建议路径 |')
        print('|---|---|---|---|---|---|---|')
        for report in scans:
            label = f"{Path(report['paths'][0]).name} [{report['sha256'][:12]}]"
            print(markdown_row(label, report))
        for error in errors:
            print(f"未扫描 {error['path']} · {error['error']}", file=sys.stderr)
    return 1 if errors or not scans else 0


if __name__ == '__main__':
    raise SystemExit(main())
