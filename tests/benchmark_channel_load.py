"""Measure opening a channel through the native C API or Xiugou's real Spider RPC."""

import argparse
import concurrent.futures
import contextlib
import hashlib
import json
import sys
import time
from pathlib import Path

from analyze_source import scrub
from jvm_trace import matching_payloads
from source_inventory import encode_json, parse_config
from source_probe_runtime import Session, sha256_file
from source_reference import Companion, XIUGOU


def digest(value):
    return hashlib.sha256(encode_json(value).encode()).hexdigest()


def probe(args, index, site, payloads, companion=None):
    folder = args.out / f'{index:02}'
    folder.mkdir()
    sample = dict(index=index, name=site['name'], key=site['key'], stages={})
    stages = sample['stages']
    native = args.dll is not None
    ext = site.get('ext') or ''
    if not isinstance(ext, str):
        ext = encode_json(ext)

    def call(label, method, values):
        started = time.perf_counter()
        stage = stages[label] = {}
        try:
            ok, raw = session.call(method, values if native else [ext, *values], args.timeout)
        finally:
            stage['ms'] = round((time.perf_counter() - started) * 1000, 2)
        # MisaTV's FFI adapter translates this exact sentinel to an empty response.
        if native and not ok and raw == method + ' 返回空':
            ok, raw = True, ''
        if not ok:
            stage['error'] = scrub(raw)[:180]
            raise ValueError(scrub(raw)[:180])
        if method == '__warm__':
            return {}, []
        doc = json.loads(raw) if raw and raw.strip() else {}
        if not isinstance(doc, dict):
            raise ValueError('invalid Spider response')
        classes = [c for c in (doc.get('class') or []) if isinstance(c, dict) and c.get('type_id') is not None]
        items = [v for v in (doc.get('list') or []) if isinstance(v, dict) and v.get('vod_id') is not None]
        stage.update(classes=len(classes), items=len(items), blank=not bool(raw and raw.strip()),
                     class_hash=digest([[c['type_id'], c.get('type_name')] for c in classes]),
                     item_hash=digest([[v['vod_id'], v.get('vod_name')] for v in items]))
        return classes, items

    try:
        if not site['api'].startswith('csp_'):
            sample['status'] = 'host'
            return sample
        if args.search and str(site.get('searchable', 1)).lower() in ('0', 'false'):
            sample['status'] = 'disabled'
            return sample
        if site.get('jar'):
            raise ValueError('benchmark requires a single fixed global JAR')
        started = time.perf_counter()
        with contextlib.ExitStack() as resources:
            if native:
                worker = Path(__file__).with_name('source_probe_runtime.py').resolve()
                session = Session([sys.executable, worker, args.dll], folder / 'stderr.log', cwd=folder)
                resources.callback(session.close)
                session.call('__ready__', [], 20)
            elif companion is None:
                session = Companion(folder, dict(siteKey=site['key'], jar=str(args.jar), api=site['api']),
                                    30, payloads=payloads)
                resources.callback(session.close)
            else:
                session = companion
                session.site = dict(siteKey=site['key'], jar=str(args.jar), api=site['api'])
            if companion is None:
                sample['startup_ms'] = round((time.perf_counter() - started) * 1000, 2)
            config = {'spider': str(args.jar), 'sites': [site | {'key': 'probe'}]}
            def warm_args(log):
                return [config, str(folder / log), args.timeout * 1000, str(folder / 'cache'),
                        args.log_level, '0' if getattr(args, 'no_result_cache', False) else None]

            call('init', '__warm__', warm_args('native.log') if native else [])

            if args.search:
                values = [args.search, 0, '1'] if native else [args.search, '1']
                call('search', 'searchContent', values)
                call('again_search', 'searchContent', values)
                if native:
                    resources.pop_all().close()
                    session = Session([sys.executable, worker, args.dll], folder / 'restart.stderr.log', cwd=folder)
                    resources.callback(session.close)
                    session.call('__ready__', [], 20)
                    call('restart_init', '__warm__', warm_args('restart.log'))
                    call('restart_search', 'searchContent', values)
                sample['status'] = 'ok'
                return sample

            def open_home(prefix):
                classes, items = call(prefix + 'home', 'homeContent', [1] if native else [])
                first = str(classes[0]['type_id']) if classes else None
                if not items:
                    try:
                        _, items = call(prefix + 'video', 'homeVideoContent', [])
                    except ValueError as error:
                        message = scrub(error)
                        if 'Spider method not found: homeVideoContent()' not in message:
                            raise
                        stages[prefix + 'video']['unsupported'] = True
                if not items and first is not None:
                    try:
                        _, items = category(prefix + 'category', first)
                    except ValueError as error:
                        stages[prefix + 'category']['error'] = scrub(error)[:180]
                sample[prefix + 'visible'] = bool(items)
                sample[prefix + 'visible_hash'] = digest([[v['vod_id'], v.get('vod_name')] for v in items])
                return first

            def category(label, tid):
                return call(label, 'categoryContent', [tid, '1', 1, '{}'] if native else [tid, '1', ''])

            first = open_home('')
            sample['open_ms'] = round(sum(stage['ms'] for stage in stages.values()), 2)
            if first is not None:
                sample['first_hash'] = digest(first)
                if 'category' not in stages:
                    category('category', first)
            if args.repeat:
                open_home('again_')
                sample['again_ms'] = round(sum(s['ms'] for k, s in stages.items() if k.startswith('again_')), 2)
            sample['status'] = 'ok'
    except (OSError, RuntimeError, ValueError) as error:
        sample.update(status='timeout' if isinstance(error, TimeoutError) else 'error', error=scrub(error)[:200],
                      failed_stage=next(reversed(stages), 'startup'))
    finally:
        (folder / 'sample.json').write_text(json.dumps(sample, ensure_ascii=False, indent=2), encoding='utf-8')
    return sample


def run_lane(args, lane, sites, payloads, prime):
    folder = args.out / f'lane-{lane}'
    folder.mkdir()
    companion = Companion(folder, {}, 30, payloads=payloads)
    try:
        if prime is not None:
            index, site = prime
            prime_args = argparse.Namespace(**(vars(args) | {'out': folder, 'repeat': False}))
            result = probe(prime_args, index, site, payloads, companion)
            if result['status'] != 'ok':
                raise RuntimeError('JVM channel warm-up failed')
        for index, site in sites:
            row = probe(args, index, site, payloads, companion)
            print(index, row['status'], row.get('open_ms', '-'), flush=True)
    finally:
        companion.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ('config', 'jar', 'out'):
        parser.add_argument(key, type=Path)
    runtime = parser.add_mutually_exclusive_group(required=True)
    runtime.add_argument('--dll', type=Path)
    runtime.add_argument('--xiugou', action='store_true')
    parser.add_argument('--workers', type=int, default=3)
    parser.add_argument('--timeout', type=int, default=45)
    parser.add_argument('--only', nargs='+', type=int)
    parser.add_argument('--repeat', action='store_true')
    parser.add_argument('--no-result-cache', action='store_true', help='disable the native Spider result cache')
    parser.add_argument('--search', metavar='KEYWORD', help='measure first and repeated search after initialization')
    parser.add_argument('--reuse-jvm', action='store_true', help='keep one Companion running per lane')
    parser.add_argument('--prime-index', type=int, help='load a different channel before measuring a shared JVM')
    parser.add_argument('--log-level', choices=['info', 'debug'], default='debug')
    args = parser.parse_args()
    if args.no_result_cache and not args.dll:
        parser.error('--no-result-cache requires --dll')
    if args.reuse_jvm and not args.xiugou:
        parser.error('--reuse-jvm requires --xiugou')
    args.jar, args.out = args.jar.resolve(strict=True), args.out.resolve()
    if args.dll:
        args.dll = args.dll.resolve(strict=True)
    sites = parse_config(args.config.read_bytes())['sites']
    prime = None
    if args.prime_index is not None:
        if not args.reuse_jvm or not 1 <= args.prime_index <= len(sites) or not args.only or args.prime_index in args.only:
            parser.error('--prime-index needs a shared JVM and a separate --only selection')
        prime = (args.prime_index, sites[args.prime_index - 1])
    payloads = matching_payloads(args.jar) if args.xiugou else ()
    args.out.mkdir(parents=True)
    meta = dict(config=sha256_file(args.config), jar=sha256_file(args.jar),
                runtime=sha256_file(args.dll or XIUGOU / 'dist/companion-service.jar'),
                payloads=[sha256_file(p) for p in payloads], workers=args.workers, timeout=args.timeout,
                repeat=args.repeat, only=args.only, log_level=args.log_level, reuse_jvm=args.reuse_jvm,
                prime_index=args.prime_index, keyword=args.search, no_result_cache=args.no_result_cache)
    (args.out / 'input.json').write_text(json.dumps(meta, indent=2), encoding='ascii')
    with concurrent.futures.ThreadPoolExecutor(args.workers) as executor:
        selected = [(i, site) for i, site in enumerate(sites, 1) if not args.only or i in args.only]
        if args.reuse_jvm:
            jobs = [executor.submit(run_lane, args, lane, selected[lane::args.workers], payloads, prime)
                    for lane in range(min(args.workers, len(selected)))]
            for job in concurrent.futures.as_completed(jobs):
                job.result()
            return
        jobs = [executor.submit(probe, args, i, site, payloads) for i, site in selected]
        for job in concurrent.futures.as_completed(jobs):
            row = job.result()
            print(row['index'], row['status'], row.get('open_ms', '-'), flush=True)


if __name__ == '__main__':
    main()
