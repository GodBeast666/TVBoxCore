import unittest
from summarize_audit_coverage import compile_coverage


class CoverageTests(unittest.TestCase):
    def test_inventory_identity_scope_and_capture_vs_playback(self):
        def channel(name, branch='A'):
            return dict(name=name, branch=[branch], kind='JAR/DEX', key='key')

        def audit(name, **kwargs):
            return {**channel(name), 'channel': name, **kwargs}

        inventory = {'channels': [channel('video'), channel('video', 'B'), channel('网盘配置')]}
        record = audit('video', sides={'native': {'candidate_count': 1, 'samples': [{'outcome': 'captured'}]}},
                       sha256='fixture', fixed={'native': {'item': 'same', 'outcome': 'fixed_selection_unavailable'},
                                               'xiugou': {'item': 'same', 'outcome': 'media_bytes'}})
        result = compile_coverage(inventory, [('paired.jsonl', 'paired', [record, audit('outside')])])
        self.assertEqual(result['audit_channels_outside_snapshot'], 1)
        observed, missing, config = (row['coverage'] for row in result['channels'])
        self.assertIn('same_item_compared', observed)
        self.assertIn('jvm_media_read', observed)
        self.assertIn('native_fixed_selection_unavailable', observed)
        self.assertNotIn('native_playback_sampled', observed)
        self.assertNotIn('same_selection_compared', observed)
        self.assertEqual(missing, ['no_matching_audit_observation'])
        self.assertEqual(config, ['cloud_login_config'])

    def test_requires_executed_search_and_ignores_failed_carrier(self):
        item = {'item': 'one', 'outcome': 'media_bytes', 'selected': [{'line': 'x', 'episode': 'y', 'play_id': 'z'}]}
        channel = {'branch': [], 'key': 'key', 'kind': 'JAR/DEX', 'name': 'title'}
        base = {**channel, 'channel': 'title', 'candidate_count': 0, 'search_total_ms': 4}
        sides = {'native': {**base, 'stages': [{'method': 'searchContent', 'DLL': {'状态': '失败'}}]}}
        paired = {**base, 'sides': sides, 'sha256': 'wrong', 'carrier_error': 'changed',
                  'fixed': {'native': item, 'xiugou': item}}
        result = compile_coverage({'channels': [channel]}, [('n', 'native', [base]), ('p', 'paired', [paired])])
        evidence = result['channels'][0]['evidence']
        self.assertEqual(evidence['native_search_observed'], ['p'])
        self.assertNotIn('same_item_compared', evidence)
        self.assertNotIn('same_selection_compared', evidence)
        self.assertNotIn('native_media_read', evidence)
        self.assertEqual(evidence['carrier_unverified'], ['p'])
        paired.pop('carrier_error')
        result = compile_coverage({'channels': [channel]}, [('p', 'paired', [paired])])
        self.assertIn('both_media_same_selection', result['channels'][0]['coverage'])

    def test_misatv_strict_coverage_does_not_merge_with_xiugou(self):
        c = {'branch': [], 'key': 'site', 'kind': 'JAR/DEX', 'name': 'video'}
        sample = {'item': 'one', 'selected': [{'line': 'x', 'episode': 'y', 'play_id': 'z'}],
                  'outcome': 'media_bytes'}
        other = {**sample, 'selected': [dict(sample['selected'][0], play_id='different')]}
        row = {**c, 'channel': c['name'], 'sha256': 'fixture',
               'fixed': {'native': sample, 'misatv': dict(sample), 'xiugou': other}}
        coverage = compile_coverage({'channels': [c]}, [('p', 'paired', [row])])['channels'][0]['coverage']
        self.assertIn('same_item_compared', coverage)
        self.assertNotIn('same_selection_compared', coverage)
        self.assertNotIn('both_media_same_selection', coverage)
        self.assertIn('misatv_same_item_compared', coverage)
        self.assertIn('misatv_same_selection_compared', coverage)
        self.assertIn('misatv_both_media_same_selection', coverage)

    def test_scrubbed_inventory_titles_can_match_but_collisions_are_not_counted(self):
        def channel(name):
            return {'branch': ['A'], 'key': 'key', 'kind': 'JAR/DEX', 'name': name}
        hidden_title = 'fixture\u200d http://example.test/a'
        row = {**channel(hidden_title), 'channel': 'fixture  <URL>', 'candidate_count': 1}
        result = compile_coverage({'channels': [channel(hidden_title)]}, [('n', 'native', [row])])
        self.assertIn('native_catalog_candidates', result['channels'][0]['coverage'])
        self.assertNotIn('example.test', result['channels'][0]['name'])
        collision = channel('fixture\u200d http://example.test/b')
        result = compile_coverage({'channels': [channel(hidden_title), collision]}, [('n', 'native', [row])])
        self.assertEqual(len(result['ambiguous_audit_identities']), 1)
        self.assertEqual(result['channels'][0]['coverage'], ['no_matching_audit_observation'])
