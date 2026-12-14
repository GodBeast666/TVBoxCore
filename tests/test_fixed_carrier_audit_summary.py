import unittest
from summarize_fixed_carrier_audit import summarize_row


class FixedAuditSummaryTests(unittest.TestCase):
    def test_config_and_missing_carrier_are_not_failures(self):
        self.assertEqual(summarize_row({'sides': {'native': {'disposition': 'cloud_login_config'}}})['result'],
                         'cloud_login_config')
        self.assertEqual(summarize_row({'carrier_error': 'TimeoutError'})['result'], 'carrier_unverified')

    def test_candidates_and_even_matching_outcomes_do_not_establish_identity(self):
        row = {'sha256': 'fixture', 'sides': {'xiugou': {'candidate_count': 20}}}
        self.assertEqual(summarize_row(row)['result'], 'fixed_sample_not_compared')
        row['fixed'] = {'native': {'item': 'one', 'outcome': 'media_bytes'},
                        'xiugou': {'item': 'two', 'outcome': 'media_bytes'}}
        self.assertEqual(summarize_row(row)['result'], 'sample_identity_unverified')

    def test_catalog_distinguishes_failed_initialization_from_empty(self):
        row = {'sha256': 'fixture', 'sides': {
            'native': {'candidate_count': 0, 'stages': [{'method': 'load_config / __warm__',
                                                         'DLL': {'状态': '失败'}}]},
            'xiugou': {'candidate_count': 0, 'stages': [{'method': 'load_config / __warm__',
                                                         'JVM': {'状态': '通过'}}]},
        }}
        result = summarize_row(row)
        self.assertEqual(result['catalog_state'], {'native': 'initialization_failed',
                                                   'xiugou': 'initialized_no_candidates'})
        self.assertEqual(result['result'], 'fixed_sample_not_compared')

    def test_http_200_application_error_is_not_counted_as_an_empty_catalog(self):
        row = {'sha256': 'fixture', 'sides': {'native': {'candidate_count': 0, 'stages': [
            {'method': 'load_config / __warm__', 'DLL': {'状态': '通过'}},
            {'method': 'categoryContent', 'DLL': {'状态': 'JSON',
              'application_http': ['OkHttp HTTP 200 JSON code=419 bytes=298']}}]}}}
        result = summarize_row(row)
        self.assertEqual(result['catalog_state']['native'], 'catalog_application_error')
        self.assertEqual(result['result'], 'fixed_sample_not_compared')

    def test_fixed_sample_status_is_not_an_attribution(self):
        response = {'item': 'one', 'outcome': 'media_http_error', 'media': [{'http': 403}]}
        row = {'sha256': 'fixture', 'fixed': {'native': response, 'xiugou': dict(response)}}
        result = summarize_row(row)
        self.assertEqual((result['result'], result['media_http']), ('both_same_media_http_error', [403]))
        row['fixed']['native']['outcome'] = 'media_bytes'
        self.assertEqual(summarize_row(row)['result'], 'only_native_read_media')
        row['fixed']['xiugou']['outcome'] = 'hls_segment_bytes'
        self.assertEqual(summarize_row(row)['result'], 'both_read_media')

    def test_range_evidence_counts_as_media_but_manifest_only_does_not(self):
        selected = [{'line': 'x', 'episode': 'first', 'play_id': 'a'}]
        row = {'sha256': 'fixture', 'fixed': {
            'native': {'item': 'one', 'outcome': 'dash_track_ranges', 'selected': selected},
            'xiugou': {'item': 'one', 'outcome': 'manifest_only', 'selected': selected},
        }}
        result = summarize_row(row)
        self.assertEqual(result['result'], 'only_native_read_media')
        self.assertEqual(result['single_side_comparison'], 'matched_selection')
        self.assertEqual(result['outcomes']['native'], 'dash_track_ranges')

    def test_same_item_does_not_imply_same_line_or_episode(self):
        selected = {'line': 'x', 'episode': 'first', 'play_id': 'a'}
        sample = {'item': 'one', 'outcome': 'media_bytes', 'selected': [selected]}
        row = {'sha256': 'fixture', 'fixed': {'native': sample, 'xiugou': dict(sample)}}
        self.assertEqual(summarize_row(row)['selection_state'], 'same_selection')
        row['fixed']['xiugou']['selected'] = [dict(selected, play_id='b')]
        mismatch = summarize_row(row)
        self.assertEqual(mismatch['selection_state'], 'different_selection')
        self.assertEqual(mismatch['result'], 'both_read_media_different_selection')
        row['fixed']['xiugou']['selected'] = []
        self.assertEqual(summarize_row(row)['selection_state'], 'native_only')
        del row['fixed']['xiugou']['selected']
        self.assertEqual(summarize_row(row)['selection_state'], 'not_recorded')

    def test_single_side_media_requires_matching_selection_for_runtime_triage(self):
        selected = [{'line': 'x', 'episode': 'first', 'play_id': 'a'}]
        row = {'sha256': 'fixture', 'fixed': {
            'native': {'item': 'one', 'outcome': 'playback_failed', 'selected': selected},
            'xiugou': {'item': 'one', 'outcome': 'media_bytes', 'selected': selected},
        }}
        result = summarize_row(row)
        self.assertEqual(result['result'], 'only_jvm_read_media')
        self.assertEqual(result['single_side_comparison'], 'matched_selection')
        row['fixed']['native']['selected'] = []
        self.assertEqual(summarize_row(row)['single_side_comparison'], 'unverified_selection')

    def test_unexpected_audit_error_preserved_and_structured_media_supported(self):
        self.assertEqual(summarize_row({'audit_error': 'RuntimeError'})['result'], 'audit_execution_failed')
        sample = {'item': 'one', 'outcome': 'range_probe_failed', 'media': {'range_verified': False}}
        row = {'sha256': 'fixture', 'fixed': {'native': sample, 'xiugou': dict(sample)}}
        self.assertEqual(summarize_row(row)['result'], 'both_stopped_same_phase')

    def test_exact_selection_missing_is_not_a_playback_comparison(self):
        for outcome in ('media_bytes', 'playback_failed'):
            with self.subTest(reference=outcome):
                row = {'sha256': 'fixture', 'fixed': {
                    'native': {'item': 'one', 'outcome': 'fixed_selection_unavailable'},
                    'xiugou': {'item': 'one', 'outcome': outcome},
                }}
                summary = summarize_row(row)
                self.assertEqual(summary['result'], 'fixed_selection_unavailable')
                self.assertEqual(summary['item'], 'one')
                self.assertNotIn('single_side_comparison', summary)

    def test_search_distinguishes_empty_values_from_calls_not_run(self):
        def result(status, count=0):
            stages = [{'method': 'load_config / __warm__', 'DLL': {'状态': '通过'}}]
            if status is not None:
                stages.append({'method': 'searchContent', 'DLL': {'状态': status}})
            row = {'keyword': 'fixture', 'sha256': 'fixture',
                   'sides': {'native': {'candidate_count': count, 'stages': stages}}}
            return summarize_row(row)['search_state']

        self.assertEqual(result(None), {'native': 'search_not_executed', 'xiugou': 'not_observed'})
        self.assertEqual(result('空字符串')['native'], 'search_empty_response')
        self.assertEqual(result('失败')['native'], 'search_call_failed')
        self.assertEqual(result('JSON')['native'], 'search_json_no_candidates')
        self.assertEqual(result('JSON', 1)['native'], 'candidates')
