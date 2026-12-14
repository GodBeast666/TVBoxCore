"""Replay the historical native matrix with pinned carriers and isolated workers."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
from hashlib import sha256
import json
from pathlib import Path
import tempfile

from stage_acceptance import AOWU, BASE, NANFENG, add_network_options, network_metadata, report, run_entry

BRANCHES = {'嗷呜': AOWU, '南风': NANFENG}


def select(rows, inventory, exclude, only=None):
    selected = {}
    for row in rows:
        index = row['index']
        if index in exclude or (only is not None and index not in only):
            continue
        source = inventory[index]
        site, branch = source['site'], row['branch']
        if (index in selected or branch not in BRANCHES or source['branch'][-1].split('┃')[-1] != branch
                or site.get('type') != 3 or site.get('jar') or site.get('key') != row['key']
                or site.get('api') != row['api']):
            raise ValueError(f'Matrix and inventory disagree at {index}')
        selected[index] = (row['api'], BRANCHES[branch])
    if only and set(only) - set(selected) - exclude:
        raise ValueError('Requested site is not in the historical matrix')
    return selected


def parse_args(argv=None):
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('dll', type=Path)
    cli.add_argument('out', type=Path)
    cli.add_argument('--base', type=Path, default=BASE)
    cli.add_argument('--exclude', nargs='+', type=int, default=[345, 495])
    cli.add_argument('--only', nargs='+', type=int)
    cli.add_argument('--workers', type=int, default=2, choices=range(1, 5))
    cli.add_argument('--timeout', type=float, default=60)
    add_network_options(cli)
    cli.add_argument('--with-companion', action=argparse.BooleanOptionalAction, default=True,
                     help='Use pinned supplemental DEX for historical AOWU entries (default: enabled)')
    cli.add_argument('--title-search', action='store_true', help='Check a category title after empty searches')
    cli.add_argument('--trace', action='store_true')
    return cli.parse_args(argv)


def main():
    args = parse_args()
    args.catalog = args.all_categories = False
    args.dll = args.dll.resolve(strict=True)
    args.out = args.out.resolve()
    raw = (args.base / 'd1-coverage/raw/iyouhun-sites-raw.json').read_bytes()
    previous = (args.base / 'sweep-r22/unified.json').read_bytes()
    inventory = {c['index']: c for c in json.loads(raw)['channels']}
    pins = select(json.loads(previous)['rows'], inventory, set(args.exclude), args.only)
    if not pins:
        raise SystemExit('Empty selection after applying --only and --exclude')
    args.out.mkdir(parents=True, exist_ok=False)
    data = dict(dll_sha256=sha256(args.dll.read_bytes()).hexdigest().upper(),
                inventory_sha256=sha256(raw).hexdigest(), matrix_sha256=sha256(previous).hexdigest(),
                **network_metadata(args), excluded=sorted(set(args.exclude)), selected=list(pins),
                workers=args.workers, timeout=args.timeout, rows=[])

    def check(index):
        with tempfile.TemporaryDirectory(dir=args.out, prefix=f'entry-{index}-') as folder:
            return run_entry(index, inventory[index]['site'], args, Path(folder), pins=pins)

    with ThreadPoolExecutor(max_workers=args.workers) as pool:
        jobs = [pool.submit(check, i) for i in pins]
        for job in as_completed(jobs):
            row = job.result()
            data['rows'].append(row)
            data['rows'].sort(key=lambda r: r['index'])
            totals = report(data, args.out / 'result.json')
            print(len(data['rows']), row['index'], *(s['status'] for s in row['stages'].values()), flush=True)
    print(totals)
    return int(bool(totals['FAIL'] or totals['NOT RUN']))


if __name__ == '__main__':
    raise SystemExit(main())
