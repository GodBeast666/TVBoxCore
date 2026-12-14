"""Compile an inventory coverage ledger from explicit native, JVM and paired audit batches."""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path

from analyze_source import scrub
from summarize_fixed_carrier_audit import MEDIA_OUTCOMES, selection_state

SKIPPED_PLAYBACK = {'captured', 'fixed_selection_unavailable', 'provider_lines',
                    'no_recognized_provider_line', 'provider_line_missing'}


def identity(row):
    return tuple(row['branch']), row['kind'], row['key'], row.get('channel', row.get('name'))


def jsonl(path):
    for line in path.read_text(encoding='utf-8-sig').splitlines():
        if line.strip():
            yield json.loads(line)


def compile_coverage(inventory, batches):
    channels = {identity(row): row for row in inventory['channels']}
    display_index = defaultdict(list)
    for key in channels:
        branch, kind, site_key, title = key
        display_index[(branch, kind, scrub(site_key), scrub(title))].append(key)
    coverage = defaultdict(lambda: defaultdict(set))
    observed = {}
    ambiguous = defaultdict(set)

    def observe(key, runtime, row, source):
        flags = coverage[key]
        if 'candidate_count' in row or row.get('stages'):
            flags[f'{runtime}_catalog_observed'].add(source)
        if row.get('candidate_count', 0) > 0:
            flags[f'{runtime}_catalog_candidates'].add(source)
        if any(stage.get('method') == 'searchContent' and
               any(stage.get(engine, {}).get('状态') not in (None, '', '未执行')
                   for engine in ('DLL', 'JVM')) for stage in row.get('stages', [])):
            flags[f'{runtime}_search_observed'].add(source)
        for sample in row.get('samples', []):
            outcome = sample.get('outcome')
            if outcome == 'fixed_selection_unavailable':
                flags[f'{runtime}_fixed_selection_unavailable'].add(source)
            if outcome and outcome not in SKIPPED_PLAYBACK:
                flags[f'{runtime}_playback_sampled'].add(source)
            if outcome in MEDIA_OUTCOMES:
                flags[f'{runtime}_media_read'].add(source)

    for source, mode, rows in batches:
        for row in rows:
            if not {'branch', 'kind', 'key', 'channel'} <= row.keys():
                continue
            branch, kind, site_key, title = identity(row)
            display_key = (branch, kind, scrub(site_key), scrub(title))
            matches = display_index.get(display_key, ())
            if len(matches) > 1:
                ambiguous[display_key].add(source)
                continue
            key = matches[0] if matches else display_key
            observed.setdefault(key, dict(branch=row['branch'], kind=row['kind'], key=row['key'], name=row['channel']))
            if mode != 'paired':
                observe(key, mode, row, source)
                continue
            sides = row.get('sides', {})
            verified = bool(row.get('sha256') and not row.get('carrier_error'))
            if row.get('carrier_error'):
                coverage[key]['carrier_unverified'].add(source)
            fixed = row.get('fixed', {}) if verified else {}
            for name in ('native', 'xiugou', 'misatv'):
                runtime = 'native' if name == 'native' else 'jvm'
                if name in sides:
                    observe(key, runtime, sides[name], source)
                if name in fixed:
                    observe(key, runtime, {'samples': [fixed[name]]}, source)
            native = fixed.get('native', {})
            for name, prefix in (('xiugou', ''), ('misatv', 'misatv_')):
                reference = fixed.get(name, {})
                if not native.get('item') or native['item'] != reference.get('item'):
                    continue
                coverage[key][prefix + 'same_item_compared'].add(source)
                if selection_state(native, reference) == 'same_selection':
                    coverage[key][prefix + 'same_selection_compared'].add(source)
                    if all(sample.get('outcome') in MEDIA_OUTCOMES for sample in (native, reference)):
                        coverage[key][prefix + 'both_media_same_selection'].add(source)

    counts = defaultdict(Counter)

    def describe(key, row):
        evidence = coverage.get(key, {})
        flags = ['cloud_login_config'] if '配置' in key[-1] else sorted(evidence)
        return {**row, 'key': scrub(row['key']), 'name': scrub(row['name']), 'coverage': flags or ['no_matching_audit_observation'],
                'evidence': {flag: sorted(sources) for flag, sources in sorted(evidence.items())}}

    report = [describe(key, row) for key, row in channels.items()]
    for row in report:
        counts[row['kind']].update(['inventory', *row['coverage']])
    outside = [describe(key, row) for key, row in observed.items() if key not in channels]
    return {'historical_inventory_entries': len(inventory['channels']), 'distinct_inventory_channels': len(channels),
            'counts_by_kind': counts, 'channels': report, 'audit_channels_outside_snapshot': len(outside),
            'outside_snapshot_channels': outside,
            'ambiguous_audit_identities': [dict(branch=key[0], kind=key[1], key=key[2], name=key[3],
                                                 evidence=sorted(sources))
                                           for key, sources in sorted(ambiguous.items())]}


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('inventory', type=Path)
    cli.add_argument('output', type=Path)
    for mode in ('native', 'jvm', 'paired'):
        cli.add_argument(f'--{mode}', nargs='+', type=Path, default=[])
    args = cli.parse_args()
    inventory = json.loads(args.inventory.read_text(encoding='utf-8-sig'))
    batches = [(str(path), mode, jsonl(path)) for mode in ('native', 'jvm', 'paired') for path in getattr(args, mode)]
    coverage = compile_coverage(inventory, batches)
    args.output.write_text(json.dumps(coverage, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
