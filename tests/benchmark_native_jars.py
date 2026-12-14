"""Benchmark native JAR warm/home/search, retaining only redacted results and ID fingerprints."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import re
from pathlib import Path
import sys
import tempfile

import analyze_source as analyzer
from source_analyzer_settings import absolutize_settings, read_settings
from source_cancellation import cancellation_scope


def summary(document):
    if not isinstance(document, dict):
        return {}
    result = {}
    for key, field in (('list', 'vod_id'), ('class', 'type_id')):
        ids = [str(item[field]) for item in analyzer.object_list(document, key) if field in item]
        result[key] = {'count': len(ids), 'id_sha256': hashlib.sha256(analyzer.encode_json(ids).encode()).hexdigest()}
    return result


def check(channel, dll, cache, root, timeout, keyword, carrier):
    with tempfile.TemporaryDirectory(dir=root) as directory, cancellation_scope(analyzer.check_nothing):
        folder = Path(directory)
        log = folder / 'native.log'
        site = {**channel.site, 'key': 'probe', 'type': 3, 'jar': str(carrier)}
        ext = analyzer.ext_argument(site.get('ext') or '', channel.base)
        site['ext'] = ext if isinstance(ext, str) else analyzer.encode_json(ext)
        session = analyzer.Session([sys.executable, Path(__file__).with_name('source_probe_runtime.py'), dll],
                                   Path(os.devnull), cwd=folder, check_cancel=analyzer.check_nothing)
        try:
            probe = analyzer.Probe(session, log, timeout, [site['ext']])
            stages = []
            calls = [('__warm__', [{'sites': [site]}, str(log), round(timeout * 1000), str(cache), 'debug', '60000']),
                     ('homeContent', [1]), ('homeContent', [1])]
            if str(site.get('searchable', 1)) != '0':
                calls.extend([('searchContent', [keyword, 0, '1'])] * 2)
            for method, values in calls:
                start = probe.offset
                result, document = probe.call(method, values)
                recent = b''
                if log.is_file():
                    with log.open('rb') as stream:
                        stream.seek(start)
                        recent = stream.read()
                stage = {'method': method, **{k: result[k] for k in ('状态', '耗时 ms', '原因', '证据') if k in result},
                         'page_cache_hit': bool(f'{method} result cache hit'.encode() in recent),
                         'completion_grace': b'draining completed result:' in recent, **summary(document)}
                # Keep only numeric phase limits and transport outcomes; raw request logs stay temporary.
                if method == '__warm__':
                    for entry in re.finditer(rb'WinHTTP phase limits connect_ms=(\d+) write_ms=(\d+) read_ms=(\d+)', recent):
                        limits = [int(value) for value in entry.groups()]
                        distinct = stage.setdefault('transport_phase_limits_ms', [])
                        if limits not in distinct and len(distinct) < 16:
                            distinct.append(limits)
                    stage['transport_timeouts'] = recent.count(b'WinHTTP transport error=12002')
                stages.append(stage)
                if probe.stopped or (method == '__warm__' and result['状态'] != '通过'):
                    break
            return {'key': channel.key, 'stages': stages}
        finally:
            session.close()


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('dll', type=Path, nargs='+')
    cli.add_argument('--output', type=Path, required=True)
    cli.add_argument('--keyword', required=True)
    cli.add_argument('--timeout', type=int, default=24)
    cli.add_argument('--rounds', type=int, default=2)
    cli.add_argument('--keys', nargs='+', required=True)
    args = cli.parse_args()
    settings = absolutize_settings(read_settings())
    channels, _, _ = analyzer.discover(settings.get('loaded_source') or settings['source'], 10, 8, 80)
    selected = [c for c in channels if c.key in args.keys and c.kind == 'JAR/DEX']
    if len({c.key for c in selected}) != len(args.keys):
        raise RuntimeError('Not all requested JAR/DEX channels were found')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.output.exists():
        raise FileExistsError(args.output)
    with tempfile.TemporaryDirectory(prefix='tvbox-repeat-native-') as temp:
        root = Path(temp)
        prepared = {}
        for index, channel in enumerate(selected):
            work = root / f'carrier-{index}'
            work.mkdir()
            metadata = {}
            carrier, _ = analyzer.prepare_jar(channel, '', work, args.timeout, metadata, root / 'carriers')
            prepared[channel.key] = (carrier, metadata['SHA256'])
        with args.output.open('x', encoding='utf-8') as output, ThreadPoolExecutor(max_workers=3) as pool:
            for trial in range(args.rounds):
                for index, choice in enumerate(args.dll):
                    dll = choice.resolve(strict=True)
                    dll_hash = hashlib.sha256(dll.read_bytes()).hexdigest()
                    def run(c):
                        jar, jar_hash = prepared[c.key]
                        row = check(c, dll, root / f'variant-{index}', root, args.timeout, args.keyword, jar)
                        return {'round': trial + 1, 'variant': index, 'dll_sha256': dll_hash, 'jar_sha256': jar_hash,
                                'query_sha256': hashlib.sha256(args.keyword.encode()).hexdigest(), **row}
                    for result in pool.map(run, selected):
                        output.write(json.dumps(result, ensure_ascii=False) + '\n')
                        output.flush()
                        print(result['variant'], trial + 1, result['key'],
                              [(s['method'], s.get('耗时 ms'), s['状态']) for s in result['stages']], flush=True)


if __name__ == '__main__':
    main()
