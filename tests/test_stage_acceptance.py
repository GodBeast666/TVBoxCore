import json
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import Mock

from stage_acceptance import STAGES, copy_pinned, report, run_stages, transport_events


class AcceptanceTests(unittest.TestCase):
    def test_rejected_catalog_is_attributed_to_one_call_only(self):
        for classes in ([], [{'type_id': 1}, {'type_id': 2}]):
            with self.subTest(classes=classes), TemporaryDirectory() as work:
                trace = Path(work) / 'debug.log'
                def reply(method, args, timeout):
                    blocked = (method == 'categoryContent' and args[0] == '1') or (method == 'homeContent' and not classes)
                    with trace.open('a', encoding='utf8') as log:
                        log.write(f'[net_crypto] OkHttp GET endpoint=PRIVATE status={403 if blocked else 200}\n')
                    return True, json.dumps({'class': classes} if method == 'homeContent' else {'list': []})
                row = dict(keyword='test', quick=0, page='1', stages={})
                run_stages(Mock(call=Mock(side_effect=reply)), {}, Path(work), row, 30, trace)
                stages = row['stages']
                self.assertNotIn('PRIVATE', str(stages))
                self.assertTrue(stages['search']['business_empty'])
                if classes:
                    first, second = stages['category']['samples']
                    self.assertEqual(first['rejected_http'], 403)
                    self.assertNotIn('rejected_http', second)
                    self.assertNotIn('rejected_http', stages['category'])
                else:
                    self.assertEqual(stages['home']['rejected_http'], 403)
                    self.assertNotIn('rejected_http', stages['home']['home_video'])

    def test_empty_search_after_http_rejection_is_not_business_empty(self):
        from analyze_source import Probe
        for statuses, hits, failed in [([403], [], True), ([403, 200], [], False),
                                       ([403], [{'vod_id': 'cached'}], False), ([], [], False)]:
            with self.subTest(statuses=statuses, hits=hits), TemporaryDirectory() as work:
                trace = Path(work) / 'debug.log'
                def reply(method, args, timeout):
                    if method != 'searchContent':
                        return True, '{}'
                    with trace.open('a', encoding='utf8') as log:
                        for status in statuses:
                            log.write(f'[net_crypto] OkHttp GET endpoint=PRIVATE path_sha256=abc '
                                      f'status={status} response_bytes=175\n')
                    return True, json.dumps({'list': hits})
                session = Mock()
                session.call.side_effect = reply
                row = dict(keyword='test', quick=0, page='1', stages={})
                run_stages(session, {}, Path(work), row, 30, trace)
                result = row['stages']['search']
                self.assertEqual(result['status'], 'FAIL' if failed else 'PASS')
                self.assertEqual(result.get('rejected_http'), 403 if failed else None)
                self.assertEqual(bool(result.get('business_empty')), not failed and not hits)
                probe = Probe(session, trace, 30, ())
                stage, doc = probe.call('searchContent', [])
                self.assertEqual(stage['状态'], '失败' if failed else 'JSON')
                self.assertEqual(doc is None, failed)
                if failed:
                    self.assertIn('403', stage['原因'])
                self.assertNotIn('PRIVATE', str(stage))
                self.assertEqual(probe.call('homeContent', [1])[0]['状态'], 'JSON')

    def test_folder_path_requires_the_selected_branch(self):
        import argparse
        from analyze_source import folder_detail_samples, folder_ordinals
        def directory(key):
            return {'vod_tag': 'folder', 'vod_id': key}
        rows = [directory('unused'), {'vod_id': 'leaf'}, directory('root')]
        pages = {'root': [directory('child'), {'vod_id': 'ignore'}],
                 'child': [directory('first'), directory('last')], 'last': [{'vod_id': 'selected'}]}
        calls = []
        def fetch(key, depth):
            calls.append((key, depth))
            return {'list': pages[key]}
        path = folder_ordinals('2,1,2')
        self.assertEqual([x[0] for x in folder_detail_samples(iter(rows), fetch, path=path)], ['selected'])
        self.assertEqual(calls, [('root', 1), ('child', 2), ('last', 3)])
        self.assertEqual(list(folder_detail_samples(rows, fetch, path=(2, 2))), [])
        self.assertEqual(list(folder_detail_samples(rows, fetch, ('root',), path=path)), [])
        self.assertEqual(list(folder_detail_samples([directory('/private')], fetch, path=(1,))), [])
        for value in ('', '0', '-1', '1,', '1,2,3,4', '1,0', 'x'):
            with self.assertRaises(argparse.ArgumentTypeError):
                folder_ordinals(value)

    def test_http_success_can_have_application_error(self):
        line = '[net_crypto] OkHttp GET endpoint=PRIVATE status=200 response_meta='
        errors = list(transport_events([line + 'status=false,code=-42,msg=PRIVATE',
                                        line + 'code=0', line + 'msg=PRIVATE code=12']))
        self.assertEqual(errors[0]['status'], 200)
        self.assertEqual(errors[0]['response_code'], -42)
        self.assertEqual(errors[1]['response_code'], 0)
        self.assertNotIn('response_code', errors[2])
        self.assertNotIn('PRIVATE', json.dumps(errors))

    def test_trace_keeps_only_numeric_metadata_and_hashes(self):
        logs = ['[http] WinHTTP timing secure=1 error=0 status=200 tls1_ms=2.3 host_sha256=' + 'a' * 64,
                '[http] WinHTTP transport error=12002 phase=connect elapsed_ms=501.8',
                '[http] loopback request port=9000 path_sha256=PRIVATE configured=0',
                '[net_crypto] OkHttp GET endpoint=PRIVATE query_names=PRIVATE headers=Cookie status=0',
                '[http] WinHTTP transport error=12002 phase=body status=200',
                '[interp] input=PRIVATE']
        events = list(transport_events(logs))
        self.assertEqual(len(events), 5)
        self.assertEqual(events[0]['host_sha256'], 'a' * 64)
        self.assertEqual(events[0]['tls1_ms'], 2.3)
        self.assertNotIn('dns_ms', events[0])
        self.assertEqual(events[1]['phase'], 'connect')
        self.assertEqual(events[2]['port'], 9000)
        self.assertEqual(events[4]['phase'], 'body')
        self.assertNotIn('PRIVATE', json.dumps(events))
        self.assertNotIn('Cookie', json.dumps(events))

    def test_trace_preserved_on_timeout_and_not_counted_twice(self):
        row = dict(stages={})
        session = Mock()
        with TemporaryDirectory() as work:
            log = Path(work) / 'debug.log'
            def fake(method, args, timeout):
                with log.open('a', encoding='utf8') as stream:
                    if method == 'homeContent':
                        stream.write('[interp] 未实现的内置方法：Ljava/lang/String;->sample([I)V\n' * 2)
                        stream.write('[interp] 未实现的内置方法：Ljava/lang/String;->other()V PRIVATE\n')
                    stream.write(f'[http] loopback request port={9000 if method == "__warm__" else 9001}\n')
                if method == 'homeContent':
                    raise TimeoutError()
                return True, ''
            session.call.side_effect = fake
            with self.assertRaises(TimeoutError):
                run_stages(session, {}, Path(work), row, 1, log)
        home = row['stages']['home']
        self.assertEqual(home['network_calls'], [[dict(kind='loopback', port=9001)]])
        self.assertEqual(home['builtin_gaps'], [dict(call=1, methods=['Ljava/lang/String;->sample([I)V'])])
        self.assertNotIn('builtin_gaps', row['stages']['load'])
        self.assertEqual(home['status'], 'FAIL')
        self.assertIn('timeout', home['error'])

    def run_sample(self, answers, **options):
        session = Mock()
        session.call.side_effect = [(True, json.dumps(doc)) if doc is not None else (False, 'error')
                                    for doc in answers]
        row = dict(index=123, api='fixture', keyword='地球', quick=0, page='2', stages={})
        run_stages(session, {}, Path('.'), row, 60, **options)
        return row, session.call.call_args_list

    def test_title_control_keeps_primary_result_and_omits_input(self):
        item = {'list': [{'vod_id': 'private-id', 'vod_name': '样本片名'}]}
        row, calls = self.run_sample([{}, {'class': [{'type_id': 1}]}, item, None, None,
                                      item, {'list': [{'vod_id': 'other', 'vod_name': 'unrelated'}]}],
                                     title_search=True)
        self.assertEqual(row['stages']['search']['status'], 'FAIL')
        self.assertEqual(calls[4].args[0], 'detailContent')
        self.assertEqual([call.args[1] for call in calls[-2:]], [['样本片名', q, '1'] for q in (0, 1)])
        control = row['title_search']
        self.assertEqual([x['status'] for x in control['calls']], ['PASS', 'FAIL'])
        self.assertNotIn('样本片名', json.dumps(control, ensure_ascii=False))
        self.assertNotIn('private-id', json.dumps(control))

    def test_title_control_skips_disabled_and_handles_worker_exit(self):
        from stage_acceptance import probe_title_search
        pages = [{'list': [{'vod_id': 1, 'vod_name': 'Example'}]}]
        session = Mock()
        row = dict(keyword='original', stages={'search': {'status': 'FAIL'}}, searchable='0')
        probe_title_search(session, pages, row, 1)
        session.call.assert_not_called()
        row['searchable'] = 1
        session.call.side_effect = TimeoutError()
        probe_title_search(session, pages, row, 1)
        self.assertEqual(len(row['title_search']['calls']), 1)
        self.assertEqual(row['stages']['search'], {'status': 'FAIL'})

    def test_empty_home_recommendations_supply_details_not_categories(self):
        item = {'list': [{'vod_id': 'PRIVATE'}]}
        row, calls = self.run_sample([{}, {'class': [], 'list': []}, item, {'list': []},
                                      {'list': [{'vod_play_from': 'line', 'vod_play_url': '1$a'}]},
                                      {'url': 'https://example.invalid/video'}])
        self.assertEqual([call.args[0] for call in calls], ['__warm__', 'homeContent', 'homeVideoContent',
                                                          'searchContent', 'detailContent', 'playerContent'])
        self.assertEqual(row['stages']['home']['status'], 'FAIL')
        self.assertNotIn('category', row['stages'])
        self.assertEqual(row['stages']['detail']['source'], 'home_video')
        self.assertNotIn('PRIVATE', json.dumps(row))
        with TemporaryDirectory() as folder:
            dest = Path(folder) / 'result.json'
            totals = report({'rows': [row], 'dll_sha256': 'fixture'}, dest)
            self.assertEqual(totals, {'PASS': 5, 'FAIL': 1, 'NOT RUN': 1})
            self.assertIn('FAIL [推荐 PASS 1] | NOT RUN', dest.with_suffix('.md').read_text('utf8'))

    def test_empty_recommendations_are_not_success(self):
        row, _ = self.run_sample([{}, {}, {'list': []}, {'list': []}])
        self.assertEqual(row['stages']['home']['home_video']['status'], 'FAIL')
        self.assertEqual(row['stages']['detail']['status'], 'NOT RUN')

    def test_rate_limited_home_does_not_trigger_extra_recommendations(self):
        row = dict(keyword='test', quick=0, page='1', stages={})
        session = Mock()
        with TemporaryDirectory() as work:
            trace = Path(work) / 'debug.log'

            def reply(method, args, timeout):
                if method == 'homeContent':
                    trace.write_text('[http] WinHTTP timing status=429 error=0', encoding='utf8')
                return True, '{}'

            session.call.side_effect = reply
            run_stages(session, {}, Path(work), row, 30, trace, all_categories=True)
        self.assertTrue(row['stages']['home']['rate_limited'])
        self.assertNotIn('home_video', row['stages']['home'])
        self.assertNotIn('homeVideoContent', [c.args[0] for c in session.call.call_args_list])

    def test_all_categories_checks_home_video_without_masking_empty_home(self):
        item = {'list': [{'vod_id': 'cat'}]}
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': i} for i in range(3)]}, item, item, item, None, {'list': []}, None
        ], all_categories=True)
        stages = row['stages']
        self.assertEqual(calls[2].args, ('homeVideoContent', [], 60))
        self.assertEqual(stages['home']['rows'], 0)
        self.assertEqual(stages['home']['home_video']['rows'], 1)
        self.assertEqual(stages['category']['status'], 'FAIL')
        self.assertEqual(stages['category']['tested'], 3)
        self.assertEqual(stages['category']['ok'], 2)
        self.assertIn('error', stages['category']['samples'][2])
        self.assertEqual(calls[5].args, ('categoryContent', ['2', '1', 1, '{}'], 60))

    def test_catalog_keeps_names_aligned_and_omits_urls(self):
        item = {'list': [{'vod_id': 'PRIVATE', 'vod_name': '示例', 'vod_pic': 'PRIVATE'},
                         {'vod_name': 'no id'}]}
        row, _ = self.run_sample([
            {}, dict(item, **{'class': [None, {'type_id': ''}, {'type_id': 0, 'type_name': '电影'},
                                        {'type_id': 'a'}, {'type_id': 'b', 'type_name': '综艺'}]}),
            item, item, {'list': []}, {'list': []}, None,
        ], catalog=True)
        samples = row['stages']['category']['samples']
        self.assertEqual([s['name'] for s in samples], ['电影', '', '综艺'])
        self.assertEqual([s['titles'] for s in samples], [['示例'], ['示例'], []])
        self.assertNotIn('PRIVATE', json.dumps(row))

    def test_public_resolver_records_original_timeout_without_media_secrets(self):
        from analyze_source import shape
        reply = dict(url='https://example.invalid/example.mp4?token=PRIVATE',
                     header={'Referer': 'PRIVATE', 'User-Agent': 'PRIVATE'}, parse=0,
                     tvbox_resolver='bili_progressive', tvbox_original_error='loopback_connect_timeout')
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'cat'}]}, {'list': []},
            {'list': [{'vod_play_from': 'B站', 'vod_play_url': '1$12+34'}]}, reply])
        self.assertEqual(calls[0].args[1][-1]['public_playback_fallback'], '1')
        player = row['stages']['player']
        self.assertEqual(player['resolver'], 'bili_progressive')
        self.assertEqual(player['original_error'], 'loopback_connect_timeout')
        self.assertEqual(shape(reply)['补充解析'], player['resolver'])
        self.assertNotIn('PRIVATE', json.dumps([row, shape(reply)]))
        reply['tvbox_resolver'] = 'PRIVATE'
        self.assertNotIn('补充解析', shape(reply))

    def test_paging_detail_provenance_and_url_list(self):
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 0}]}, {'list': [{'vod_id': 'cat'}]},
            {'list': [{'vod_id': 'search'}]},
            {'list': [{'vod_play_from': 'line', 'vod_play_url': 'name$episode'}]},
            {'url': ['HD', 'https://example.invalid/video?token=PRIVATE'], 'header': '{"Cookie":"PRIVATE"}'},
        ])
        self.assertEqual(calls[3].args, ('searchContent', ['地球', 0, '2'], 60))
        self.assertEqual(calls[4].args[1], ['cat'])
        self.assertEqual(calls[5].args[1], ['line', 'episode', ''])
        self.assertEqual(row['stages']['player']['header_names'], ['Cookie'])
        self.assertNotIn('PRIVATE', json.dumps(row))
        self.assertEqual([row['stages'][s]['status'] for s in STAGES], ['PASS'] * 7)

    def test_returned_url_is_not_a_direct_playback_claim(self):
        for reply in [{'url': 'magnet:?xt=PRIVATE'}, {'url': 'https://example.invalid/watch', 'jx': 1}]:
            row, _ = self.run_sample([
                {}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'cat'}]}, {'list': []},
                {'list': [{'vod_play_from': 'A', 'vod_play_url': '1$a'}]}, reply])
            player = row['stages']['player']
            self.assertEqual(player['status'], 'PASS')
            self.assertTrue(player['resolution_required'])
            self.assertNotIn('PRIVATE', json.dumps(row))

    def test_invalid_proxy_and_port_do_not_mask_valid_line(self):
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'cat'}]}, {'list': []},
            {'list': [{'vod_play_from': 'A$$$B$$$C', 'vod_play_url': '1$a$$$1$b$$$1$c'}]},
            {'url': 'http://127.0.0.1:-1/proxy'}, {'url': 'http://example.invalid:65536/file'},
            {'url': 'https://example.invalid/movie', 'headers': {'Referer': 'PRIVATE'}},
        ])
        player = row['stages']['player']
        self.assertEqual((player['status'], player['attempts'], player['scheme']), ('PASS', 3, 'https'))
        self.assertEqual(player['header_names'], ['Referer'])
        self.assertNotIn('PRIVATE', json.dumps(row))

    def test_player_spreads_three_attempts_over_available_lines(self):
        answers = [{}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'cat'}]}, {'list': []},
                   {'list': [{'vod_play_from': 'A$$$B', 'vod_play_url': '1$a#2$b#3$c$$$1$d'}]}]
        row, calls = self.run_sample([*answers, {}, None, {}])
        self.assertEqual([call.args[1][:2] for call in calls[5:]], [['A', 'a'], ['B', 'd'], ['A', 'b']])
        self.assertEqual(row['stages']['player']['lines_tested'], 2)
        self.assertEqual(row['stages']['player']['status'], 'FAIL')
        row, calls = self.run_sample([*answers, None, {'url': 'https://example.invalid/video'}])
        self.assertEqual(len(calls), 7)
        self.assertEqual(row['stages']['player']['status'], 'PASS')
        self.assertNotIn('error', row['stages']['player'])

    def test_limit_stops_player_retries_and_optional_title_lookup(self):
        row = dict(keyword='test', quick=0, page='1', stages={})
        session = Mock()
        with TemporaryDirectory() as work:
            trace = Path(work) / 'debug.log'
            replies = iter([{}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'v', 'vod_name': 'Title'}]},
                            {'list': []}, {'list': [{'vod_play_from': 'A', 'vod_play_url': '1$a#2$b'}]}])

            def reply(method, args, timeout):
                if method == 'playerContent':
                    trace.write_text('[http] WinHTTP timing status=429 error=0', encoding='utf8')
                    return False, 'empty'
                return True, json.dumps(next(replies))

            session.call.side_effect = reply
            run_stages(session, {}, Path(work), row, 30, trace, title_search=True)
        self.assertEqual(session.call.call_count, 6)
        self.assertNotIn('title_search', row)
        self.assertTrue(row['stages']['player']['rate_limited'])
        self.assertEqual(row['stages']['player']['status'], 'FAIL')

    def test_folder_depth_and_provenance(self):
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'PRIVATE', 'vod_tag': ' Directory '}]},
            {'list': []}, {'list': [{'vod_id': 'next', 'vod_tag': 1}]}, {'list': [{'vod_id': 0}]}, None,
        ])
        self.assertEqual(calls[4].args, ('categoryContent', ['PRIVATE', '1', 1, '{}'], 60))
        self.assertEqual(calls[6].args, ('detailContent', ['0'], 60))
        self.assertEqual(row['stages']['detail']['source'], 'folder')
        category = row['stages']['category']
        self.assertEqual(category['rows'], 1)
        self.assertEqual([s['leaves'] for s in category['folder_samples']], [0, 1])
        self.assertNotIn('PRIVATE', json.dumps(row))

    def test_folder_uses_same_distinct_leaf_budget_and_stops_at_playable_sample(self):
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'root', 'vod_tag': 1}]}, {'list': []},
            {'list': [{'vod_id': 'sub', 'vod_tag': 1}, {'vod_id': 'first'}, {'vod_id': 'first'},
                      {'vod_id': 'second'}, {'vod_id': 'third'}]},
            {'list': []}, {'list': [{'vod_play_from': 'A', 'vod_play_url': 'title$id'}]},
            {'url': 'https://example.invalid/video'}])
        self.assertEqual([c.args[1] for c in calls[5:]], [['first'], ['second'], ['A', 'id', '']])
        detail = row['stages']['detail']
        self.assertEqual([s['source'] for s in detail['samples']], ['folder', 'folder'])
        self.assertEqual(detail['status'], 'PASS')

    def test_mixed_folder_continues_after_bad_leaf_without_repeating_an_id(self):
        session = Mock()
        folder = {'vod_tag': 'folder', 'vod_id': 'sub'}
        leaf = {'vod_id': 'bad'}
        responses = [{}, {'class': [{'type_id': 1}]}, {'list': [dict(folder, vod_id='root')]},
                     {'list': []}, {'list': [folder, leaf]},
                     '未捕获 Java 异常：Ljava/lang/ArrayIndexOutOfBoundsException;',
                     {'list': [leaf, {'vod_id': 'good'}]},
                     {'list': [{'vod_play_from': 'A', 'vod_play_url': '1$a'}]},
                     {'url': 'https://example.invalid/video'}]
        session.call.side_effect = [(False, x) if isinstance(x, str) else (True, json.dumps(x)) for x in responses]
        row = dict(keyword='example', quick=0, page='1', stages={})
        run_stages(session, {}, Path('.'), row, 30)
        self.assertEqual([c.args[0] for c in session.call.call_args_list[4:]],
                         ['categoryContent', 'detailContent', 'categoryContent', 'detailContent', 'playerContent'])
        self.assertEqual([s['status'] for s in row['stages']['detail']['samples']], ['FAIL', 'PASS'])
        self.assertEqual(row['stages']['player']['status'], 'PASS')

    def test_mixed_folder_stops_on_success_and_limits_total_details(self):
        from stage_acceptance import folder_detail_samples
        rows = [{'vod_tag': 'folder', 'vod_id': str(i)} for i in (1, 2, 3)]
        fetch = Mock(side_effect=lambda key, depth: {'list': [{'vod_id': key + suffix} for suffix in 'ab']})
        samples = folder_detail_samples(rows, fetch)
        self.assertEqual(next(samples)[0], '1a')
        fetch.assert_called_once_with('1', 1)
        self.assertEqual([item[0] for item in samples], ['1b', '2a'])
        self.assertEqual(fetch.call_count, 2)

    def test_folder_cycle_empty_page_and_budget(self):
        def folders(*ids):
            return {'list': [{'vod_id': value, 'vod_tag': 'folder'} for value in ids]}
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}]}, folders('1', '/local', r'C:\local', 'a', 'a', 'b', 'c', 'd'),
            {'list': []}, folders('a'), folders(), None,
        ])
        self.assertEqual([c.args[1][0] for c in calls[4:]], ['a', 'b', 'c'])
        self.assertEqual(row['stages']['detail']['status'], 'NOT RUN')
        samples = row['stages']['category']['folder_samples']
        self.assertEqual([s['status'] for s in samples], ['PASS', 'FAIL', 'FAIL'])
        self.assertEqual(samples[1]['error'], 'No child IDs')

    def test_detail_records_empty_first_sample_before_playing_second(self):
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}]},
            {'list': [{'vod_id': 'PRIVATE'}, {'vod_id': 'PRIVATE'}, {'vod_id': 'dir', 'vod_tag': 1},
                      {'vod_id': 'second'}]}, {'list': []},
            {'list': [{'vod_play_from': 'line', 'vod_play_url': ''}]},
            {'list': [{'vod_play_from': 'line', 'vod_play_url': 'name$episode'}]},
            {'url': 'https://example.invalid/video'}])
        self.assertEqual([c.args[1] for c in calls[4:]], [['PRIVATE'], ['second'], ['line', 'episode', '']])
        detail = row['stages']['detail']
        self.assertEqual(detail['status'], 'PASS')
        self.assertNotIn('error', detail)
        self.assertEqual([s['episodes'] for s in detail['samples']], [0, 1])
        self.assertEqual(detail['samples'][0]['error'], 'No episodes')
        self.assertEqual(detail['id_sha256'], detail['samples'][1]['id_sha256'])
        self.assertNotIn('PRIVATE', json.dumps(row))

    def test_detail_budget_requires_declared_episodes_with_lines(self):
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}, {'type_id': 2}]},
            {'list': [{'vod_id': 'a'}, {'vod_id': 'b'}]}, {'list': [{'vod_id': 'c'}]},
            {'list': [{'vod_id': 's'}]}, {'list': [{'vod_play_url': 'name$episode'}]},
            {'list': [{'vod_play_from': 'line', 'vod_id': 'https://example.invalid/movie.mp4'}]},
            {'list': []}])
        self.assertEqual([c.args[1] for c in calls[5:]], [['a'], ['c'], ['s']])
        self.assertEqual(row['stages']['detail']['status'], 'FAIL')
        self.assertNotIn('player', row['stages'])

    def test_home_leaf_does_not_mask_failed_category(self):
        row, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}], 'list': [{'vod_id': 0}]}, {'list': []}, {'list': []},
            {'list': [{'vod_play_from': 'line', 'vod_play_url': 'name$episode'}]}, {}])
        self.assertEqual(calls[4].args[1], ['0'])
        self.assertEqual(row['stages']['detail']['source'], 'home')
        self.assertEqual(row['stages']['category']['status'], 'FAIL')

    def test_search_leaf_precedes_directory_probe(self):
        _, calls = self.run_sample([
            {}, {'class': [{'type_id': 1}]}, {'list': [{'vod_id': 'folder', 'vod_tag': 1}]},
            {'list': [{'vod_id': 'x', 'vod_tag': 'folder'}, {'vod_id': 'movie'}]}, None,
        ])
        self.assertEqual(calls[4].args, ('detailContent', ['movie'], 60))

    def test_empty_search_and_partial_category(self):
        row, _ = self.run_sample([
            {}, {'class': [{'type_id': '1'}, {'type_id': '2'}]}, {'list': [{'vod_id': 'one'}]},
            None, {'list': []}, None,
        ])
        stages = row['stages']
        self.assertTrue(stages['search']['business_empty'])
        self.assertEqual(stages['category']['status'], 'FAIL')
        self.assertEqual(stages['category']['ok'], 1)
        self.assertEqual(stages['detail']['status'], 'FAIL')
        self.assertNotIn('player', stages)

    def test_totals_include_unrun_and_match_markdown(self):
        row, _ = self.run_sample([None])
        with TemporaryDirectory() as folder:
            dest = Path(folder) / 'result.json'
            totals = report({'rows': [row], 'dll_sha256': 'fixture'}, dest)
            self.assertEqual(totals, {'PASS': 0, 'FAIL': 1, 'NOT RUN': 6})
            self.assertEqual(json.loads(dest.read_text('utf8'))['totals'], totals)
            self.assertIn('PASS 0 / FAIL 1 / NOT RUN 6', dest.with_suffix('.md').read_text('utf8'))

    def test_empty_response_is_distinct_from_malformed_json(self):
        for raw, expected in [('', 'homeContent returned an empty string'), ('{', 'Invalid JSON object')]:
            session = Mock()
            session.call.side_effect = [(True, ''), (True, raw), (False, 'unavailable')]
            row = dict(keyword='test', quick=0, page='1', stages={})
            run_stages(session, {}, Path('.'), row, 30)
            self.assertEqual(row['stages']['home']['error'], expected)

    def test_reject_hash_mismatch(self):
        with TemporaryDirectory() as folder:
            source = Path(folder) / 'fixture'
            source.write_bytes(b'wrong input')
            with self.assertRaisesRegex(ValueError, 'SHA-256'):
                copy_pinned(source, Path(folder) / 'copy', '0' * 64)


if __name__ == '__main__':
    unittest.main()
