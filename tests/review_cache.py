"""Measure a pinned native site with empty cache, same process, and disk reuse."""
import argparse
from contextlib import closing
from hashlib import sha256
import json
from pathlib import Path
import re
import tempfile
from time import perf_counter

from stage_acceptance import (BASE, PINS, add_network_options, digest, encode_json, entry_metadata,
                              ids, native_session, network_metadata, prepare_entry, scrub, warm_args)


def observations(lines, method):
    result = {}
    for line in lines:
        if method == '__warm__':
            source = re.search(r'\[loader\] JAR index (built|disk|memory|partial) sha256=', line)
            if source:
                result['jar_index'] = source[1]
        elif f'{method} result cache hit' in line:
            result['cache_hit'] = True
    return result


def measure(session, log, method, args, timeout):
    start_offset = log.stat().st_size if log.exists() else 0
    started = perf_counter()
    ok, raw = session.call(method, args, timeout)
    result = dict(ms=round((perf_counter() - started) * 1000, 2))
    if log.exists():
        with log.open('rb') as stream:
            stream.seek(start_offset)
            result.update(observations((line.decode('utf8', 'replace') for line in stream), method))
    if not ok:
        result['error'] = scrub(raw)
        return result, []
    if method == '__warm__':
        return result, []
    try:
        doc = json.loads(raw)
    except ValueError:
        result['error'] = 'Invalid JSON'
        return result, []
    items = ids(doc)
    classes = ids(doc, 'class', 'type_id')
    result.update(rows=len(items), ids_sha256=digest(encode_json(items)), response_sha256=digest(raw))
    if method == 'homeContent':
        result.update(classes=len(classes), classes_sha256=digest(encode_json(classes)))
    return result, classes


def checks(stages):
    cold, repeat, restart = [stages.get(phase, {}) for phase in ('cold', 'repeat', 'restart')]
    same = ('response_sha256', 'ids_sha256', 'classes_sha256', 'tid_sha256')
    def equal(left, right, key, fields):
        return all(left.get(key, {}).get(f) == right.get(key, {}).get(f) for f in fields)

    return dict(
        built_then_disk=(cold.get('init', {}).get('jar_index') == 'built' and
                         restart.get('init', {}).get('jar_index') == 'disk'),
        nonempty=all(run.get(key, {}).get('rows', 0) > 0
                     for run in (cold, repeat, restart) for key in ('category', 'search')),
        repeat_hits=all(repeat.get(key, {}).get('cache_hit') for key in ('home', 'category', 'search')),
        repeat_identical=all(cold.get(key, {}).get('response_sha256') and equal(cold, repeat, key, same)
                             for key in ('home', 'category', 'search')),
        restart_same_ids=all(cold.get(key, {}).get('ids_sha256') and equal(cold, restart, key, same[1:])
                             for key in ('home', 'category', 'search')),
    )


def benchmark(args, site, index, work):
    row = entry_metadata(index, PINS)
    config, command = prepare_entry(row, site, args, work)
    for kind in ('cold', 'restart'):
        log = work / f'{kind}.log'
        with closing(native_session(command, work, args)) as session:
            session.call('__ready__', [], args.timeout)
            init, _ = measure(session, log, '__warm__', warm_args(config, work, log), args.timeout)
            row['stages'][kind] = {'init': init}
            if 'error' in init:
                break
            for phase in (('cold', 'repeat') if kind == 'cold' else ('restart',)):
                times = row['stages'].setdefault(phase, {})
                times['home'], classes = measure(session, log, 'homeContent', [1], args.timeout)
                if classes:
                    times['category'], _ = measure(session, log, 'categoryContent',
                                                    [classes[0], '1', 1, '{}'], args.timeout)
                    times['category']['tid_sha256'] = digest(classes[0])
                times['open_ms'] = round(sum(t['ms'] for t in times.values()), 2)
                times['search'], _ = measure(session, log, 'searchContent',
                                              [row['keyword'], row['quick'], row['page']], args.timeout)
    row['checks'] = checks(row['stages'])
    return row


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('dll', type=Path)
    cli.add_argument('out', type=Path)
    cli.add_argument('--base', type=Path, default=BASE)
    cli.add_argument('--index', type=int, choices=PINS, nargs='+', default=[75, 207])
    cli.add_argument('--with-companion', action='store_true')
    add_network_options(cli)
    cli.add_argument('--timeout', type=float, default=60)
    args = cli.parse_args()
    args.dll = args.dll.resolve(strict=True)
    args.out = args.out.resolve()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    raw = json.loads((args.base / 'd1-coverage/raw/iyouhun-sites-raw.json').read_text('utf8'))
    sites = {s['index']: s.get('site') or {} for s in raw['channels']}
    data = dict(dll_sha256=sha256(args.dll.read_bytes()).hexdigest().upper(), **network_metadata(args), rows=[])
    with args.out.open('x', encoding='utf8') as output:
        for index in args.index:
            with tempfile.TemporaryDirectory(dir=args.out.parent) as work:
                try:
                    row = benchmark(args, sites[index], index, Path(work))
                except (RuntimeError, ValueError, OSError) as exc:
                    row = dict(index=index, error=scrub(exc))
                data['rows'].append(row)
        json.dump(data, output, ensure_ascii=False, indent=2)
    # The server can legitimately update its catalogue between processes.
    required = ('built_then_disk', 'nonempty', 'repeat_hits', 'repeat_identical')
    return int(any('error' in r or not all(r['checks'][k] for k in required) for r in data['rows']))


if __name__ == '__main__':
    raise SystemExit(main())
