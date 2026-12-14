"""Summarize fixed-carrier audit results without treating missing samples as passes."""

import argparse
from collections import Counter
import json
from pathlib import Path


MEDIA_OUTCOMES = frozenset({
    'media_bytes', 'hls_segment_bytes', 'dash_track_ranges', 'media_seek_ok',
    'media_bytes_seek_unverified', 'muted_play_seek_verified', 'original_ranges_verified',
})


def catalog_state(side, runtime):
    if not side:
        return 'not_observed'
    if side.get('disposition') == 'cloud_login_config':
        return 'config_only'
    engine = 'DLL' if runtime == 'native' else 'JVM'
    stages = side.get('stages', [])
    warm = next((stage.get(engine, {}).get('状态') for stage in stages
                 if stage.get('method') == 'load_config / __warm__'), None)
    if warm == '失败':
        return 'initialization_failed'
    if side.get('candidate_count', 0) > 0:
        return 'candidates'
    if side.get('budget_exhausted'):
        return 'budget_exhausted'
    if any(stage.get(engine, {}).get('application_http') for stage in stages
           if stage.get('method') in ('homeContent', 'homeVideoContent', 'categoryContent', 'searchContent')):
        return 'catalog_application_error'
    if any(stage.get(engine, {}).get('状态') == '失败' for stage in stages):
        return 'catalog_call_failed'
    if side.get('candidate_count') == 0 and warm == '通过':
        return 'initialized_no_candidates'
    return 'not_observed'


def search_state(side, runtime):
    if not side:
        return 'not_observed'
    state = catalog_state(side, runtime)
    if state in ('config_only', 'initialization_failed', 'budget_exhausted'):
        return state
    engine = 'DLL' if runtime == 'native' else 'JVM'
    status = next((stage.get(engine, {}).get('状态') for stage in side.get('stages', [])
                   if stage.get('method') == 'searchContent'), None)
    if status == '失败':
        return 'search_call_failed'
    if status == '空字符串':
        return 'search_empty_response'
    if status == 'JSON':
        if side.get('candidate_count', 0) > 0:
            return 'candidates'
        if any(stage.get(engine, {}).get('application_http') for stage in side.get('stages', [])
               if stage.get('method') == 'searchContent'):
            return 'search_application_error'
        return 'search_json_no_candidates'
    if status == '返回非 JSON':
        return 'search_non_json_response'
    return 'search_not_executed'


def selection_state(native, jvm):
    """Compare only recorded line / episode / play-ID fingerprints."""
    if 'selected' not in native or 'selected' not in jvm:
        return 'not_recorded'
    left, right = native['selected'], jvm['selected']
    if not left or not right:
        if left:
            return 'native_only'
        if right:
            return 'xiugou_only'
        return 'neither_selected'
    fields = ('line', 'episode', 'play_id')
    if any(not all(entry.get(key) for key in fields) for entry in left + right):
        return 'incomplete_fingerprints'
    return 'same_selection' if left == right else 'different_selection'


def media_http_codes(sample):
    media = sample.get('media')
    if not isinstance(media, list):
        return []
    return [step['http'] for step in media if isinstance(step, dict) and step.get('http')]


def summarize_row(row):
    info = {name: row[name] for name in ('branch', 'key', 'channel', 'kind', 'sha256') if name in row}
    sides = row.get('sides', {})
    info['catalog_candidates'] = {name: sides.get(name, {}).get('candidate_count')
                                  for name in ('native', 'xiugou')}
    info['catalog_state'] = {name: catalog_state(sides.get(name, {}), name)
                             for name in ('native', 'xiugou')}
    if row.get('keyword'):
        info['keyword'] = row['keyword']
        info['search_state'] = {name: search_state(sides.get(name, {}), name)
                                for name in ('native', 'xiugou')}
    if row.get('disposition') == 'cloud_login_config' or any(
            side.get('disposition') == 'cloud_login_config' for side in sides.values()):
        info['result'] = 'cloud_login_config'
        return info
    if row.get('audit_error'):
        info['result'] = 'audit_execution_failed'
        info['audit_error'] = row['audit_error']
        return info
    if row.get('carrier_error') or not row.get('sha256'):
        info['result'] = 'carrier_unverified'
        if row.get('carrier_error'):
            info['carrier_error'] = row['carrier_error']
        return info

    fixed = row.get('fixed', {})
    native, jvm = (fixed.get(name, {}) for name in ('native', 'xiugou'))
    a, b = native.get('outcome'), jvm.get('outcome')
    info['outcomes'] = dict(native=a, xiugou=b)
    info['selection_state'] = selection_state(native, jvm)
    if fixed.get('misatv'):
        reference = fixed['misatv']
        info['misatv_outcome'] = reference.get('outcome')
        info['misatv_same_item'] = bool(native.get('item') and native['item'] == reference.get('item'))
    if not a or not b:
        result = 'fixed_sample_not_compared'
    elif not native.get('item') or native.get('item') != jvm.get('item'):
        result = 'sample_identity_unverified'
    elif 'fixed_selection_unavailable' in (a, b):
        info['item'] = native['item']
        result = 'fixed_selection_unavailable'
        info['same_line_and_episode_counts'] = {
            name: sample['same_line_and_episode_count']
            for name, sample in (('native', native), ('xiugou', jvm))
            if 'same_line_and_episode_count' in sample}
    else:
        info['item'] = native['item']
        if (a in MEDIA_OUTCOMES) != (b in MEDIA_OUTCOMES):
            info['single_side_comparison'] = (
                'matched_selection' if info['selection_state'] == 'same_selection' else 'unverified_selection')
        if a in MEDIA_OUTCOMES and b in MEDIA_OUTCOMES:
            result = ('both_read_media_different_selection'
                      if info['selection_state'] == 'different_selection' else 'both_read_media')
        elif a in MEDIA_OUTCOMES:
            result = 'only_native_read_media'
        elif b in MEDIA_OUTCOMES:
            result = 'only_jvm_read_media'
        else:
            codes = [media_http_codes(sample) for sample in (native, jvm)] if a == b == 'media_http_error' else []
            if codes and codes[0] and codes[0] == codes[1]:
                result = 'both_same_media_http_error'
                info['media_http'] = codes[0]
            elif a == b and native.get('phase') == jvm.get('phase'):
                result = 'both_stopped_same_phase'
                info['phase'] = native.get('phase')
            else:
                result = 'both_no_media_different_outcome_or_phase'
    info['result'] = result
    return info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path, help='One fixed-carrier JSONL batch')
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    details = [summarize_row(json.loads(line)) for line in args.input.read_text(encoding='utf-8-sig').splitlines()
               if line.strip()]
    result = {'branches': len({tuple(row.get('branch', ())) for row in details}),
              'counts': dict(Counter(row['result'] for row in details)),
              'selection_counts': dict(Counter(row['selection_state'] for row in details
                                               if 'selection_state' in row)),
              'single_side_comparison_counts': dict(Counter(row['single_side_comparison'] for row in details
                                                            if 'single_side_comparison' in row)),
              'search_counts': {side: dict(Counter(row['search_state'][side] for row in details
                                                  if 'search_state' in row))
                                for side in ('native', 'xiugou')},
              'catalog_counts': {side: dict(Counter(row['catalog_state'][side] for row in details))
                                 for side in ('native', 'xiugou')}, 'channels': details}
    args.output.write_text(json.dumps(result, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    print(json.dumps(result['counts'], sort_keys=True))


if __name__ == '__main__':
    main()
