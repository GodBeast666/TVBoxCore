import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
from analyze_source import analyze, can_match_catalog, catalog_matches, load_native_home, rate_limited


class DetailSelectionTests(unittest.TestCase):
    def run_sample(self, number, *, media=False, limited=False):
        channel = SimpleNamespace(kind='HTTP', direct_kind='', vip_flags=[], base='', site={'type': 4},
                                  key='fixture', api='https://example.invalid/')
        args = SimpleNamespace(native_only=True, source_ext='', class_name='', dll=Path(__file__), timeout=1,
                               category=None, categories=0, keyword='', detail_id=None, flag=None,
                               detail_sample=number, probe_cloud_lines=True, probe_preview_media=media)
        report = {'阶段': [], '频道': {}, '说明': []}
        docs = [{'list': [{'vod_id': s} for s in ('first', 'first', 'second')]},
                {'list': [{'vod_play_from': '夸克原画$$$夸克普画', 'vod_play_url': '1$a$$$1$a'}]},
                {'url': '', 'parse': 0, 'jx': 0}, {'url': 'https://video.quark.cn/example'}]
        if limited:
            docs[1]['list'][0]['vod_play_from'] += '$$$夸克原画#02'
            docs[1]['list'][0]['vod_play_url'] += '$$$1$b'
        with TemporaryDirectory() as work, patch('analyze_source.Session') as session, \
                patch('analyze_source.warm_native', return_value=({'状态': '通过'}, None)), \
                patch('analyze_source.probe_preview', return_value={'状态': '通过'}) as probe:
            if limited:
                probe.return_value = {'状态': '失败', '请求': [{'http': 429}]}
            session.return_value.call.side_effect = [(True, json.dumps(doc)) for doc in docs]
            analyze(channel, args, Path(work), report, Mock(), Mock())
            calls = session.return_value.call.call_args_list
        return report, calls, probe

    def test_only_selected_detail_and_opt_in_preview_read(self):
        for enabled in (False, True):
            report, calls, probe = self.run_sample(2, media=enabled)
            self.assertEqual([c.args[0] for c in calls], ['homeContent', 'detailContent', 'playerContent', 'playerContent'])
            self.assertEqual(calls[1].args[1], ['second'])
            self.assertEqual(report['阶段'][2]['输入']['样本'], 2)
            self.assertEqual(report['阶段'][-2]['DLL']['状态'], '失败')
            self.assertTrue(report['阶段'][-1]['DLL']['同集普画'])
            self.assertEqual('普画媒体首读' in report, enabled)
            self.assertEqual(probe.call_count, int(enabled))

    def test_preview_rate_limit_stops_further_lines_without_changing_player_result(self):
        report, calls, probe = self.run_sample(2, media=True, limited=True)
        self.assertEqual(len(calls), 4)
        probe.assert_called_once()
        self.assertEqual(report['阶段'][-1]['DLL']['状态'], 'JSON')
        self.assertEqual(report['普画媒体首读']['状态'], '失败')
        self.assertIn('HTTP 429', report['说明'][-1])

    def test_missing_sample_never_substitutes_another_item(self):
        report, calls, probe = self.run_sample(3, media=True)
        self.assertEqual(len(calls), 1)
        self.assertIn('第 3 个', report['未执行阶段']['详情'])
        probe.assert_not_called()

    def test_cli_rejects_conflicting_or_out_of_range_selection_before_discovery(self):
        for options in (['--detail-id', 'id', '--detail-sample', '1'], ['--detail-sample', '4'],
                        ['--probe-preview-media'], ['--probe-original-media'], ['--probe-public-media']):
            p = subprocess.run([sys.executable, '-B', str(Path(__file__).with_name('analyze_source.py')),
                                'fixture', '--channel', '1', '--native-only', *options], capture_output=True)
            self.assertEqual(p.returncode, 2)
            self.assertIn(options[0].encode(), p.stderr)


class CatalogSearchTests(unittest.TestCase):
    def test_only_http_status_marks_rate_limit(self):
        for event in ('WinHTTP status=429 bytes=0', 'OkHttp HTTP 429 JSON code=400 bytes=12'):
            self.assertTrue(rate_limited({'证据': [event]}))
        self.assertFalse(rate_limited({'证据': ['WinHTTP status=200 bytes=429', 'WinHTTP status=4290',
                                              'OkHttp HTTP 200 JSON code=429 bytes=10']}))

    def test_empty_spider_keeps_status_and_returns_only_matching_leaves(self):
        stage = {'状态': '失败', '原因': 'searchContent 返回空', '证据': ['Java worker drain workers=1']}
        self.assertTrue(can_match_catalog(None, stage))
        self.assertEqual(stage['状态'], '失败')
        self.assertTrue(can_match_catalog(None, {'状态': '空字符串'}))
        self.assertTrue(can_match_catalog({'list': []}, {'状态': 'JSON'}))
        leaf = {'vod_id': 0, 'vod_name': 'My Music'}
        page = {'list': [leaf, dict(leaf, vod_id=1, vod_tag='folder'), dict(leaf, vod_id=2, vod_name='Other')]}
        self.assertEqual(catalog_matches('music', [page, page]), {'list': [leaf]})

    def test_no_fallback_for_failure_or_unavailable_side(self):
        for stage in ({'状态': '未执行'}, {'状态': '失败', '原因': 'searchContent 超时'},
                      {'状态': '失败', '原因': 'searchContent 返回空', '证据': ['WinHTTP status=403 bytes=0']},
                      {'状态': '空字符串', '证据': ['WinHTTP transport error=12002']},
                      {'状态': '空字符串', '证据': ['OkHttp HTTP 200 JSON code=-101 bytes=12']}):
            with self.subTest(stage=stage):
                self.assertFalse(can_match_catalog(None, stage))


class HomeRetryTests(unittest.TestCase):
    def test_empty_then_catalog_records_both_attempts(self):
        first = {'状态':'失败', '原因':'homeContent 返回空', '耗时 ms':11}
        doc = {'class':[{'type_id':1}]}
        p = Mock(stopped=False); p.call.side_effect=[(first,None),({'状态':'JSON','耗时 ms':2},doc)]
        result, response = load_native_home(p, Mock(), Mock())
        self.assertIs(response, doc); self.assertEqual(p.call.call_count, 2)
        self.assertEqual((result['首页首轮'],result['耗时 ms']), (first,13))

    def test_skip_success_forbidden_and_stopped_sessions(self):
        for stopped, first in [(False, {'状态':'JSON'}), (True, {'状态':'失败','原因':'homeContent 返回空'}),
                               (False, {'状态':'失败','原因':'homeContent 返回空','证据':['WinHTTP status=403 bytes=0']})]:
            with self.subTest(first=first):
                p=Mock(stopped=stopped); p.call.return_value=(first,None)
                self.assertEqual(load_native_home(p, Mock(), Mock()),(first,None)); p.call.assert_called_once()

    def test_cancel_before_second_request(self):
        p=Mock(stopped=False); p.call.return_value=({'状态':'失败','原因':'Spider 返回空结果，期间收到 HTTP 503'},None)
        with self.assertRaises(InterruptedError): load_native_home(p,Mock(side_effect=InterruptedError),Mock())
        p.call.assert_called_once()
