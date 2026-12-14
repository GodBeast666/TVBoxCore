import hashlib
import json
from pathlib import Path
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch
from analyze_source import Probe, read_evidence
from audit_analyzer_playback import (ExactSelectionMissing, audit, make_pin, match_exact_selection,
                                     match_pin, probe_media, read_pin, selection_fingerprint)
from source_playback import Episode, PlaybackRelay, origin
from source_probe_runtime import proxy_failure
from source_cancellation import AnalysisCancelled
from source_media_probe import (NativeProbeScope, PublicMediaRedirect,
                                probe_original, probe_preview, probe_public, quark_preview_url)


class SamplePinTests(unittest.TestCase):
    def test_round_trip_without_media_url_and_match_after_line_reorder(self):
        first = Episode('A', '01', 'old-media-url')
        pin = make_pin('scope', {'vod_id': 123, 'vod_play_url': 'private'}, first, 0)
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'pin.json'
            path.write_text(json.dumps(pin), encoding='utf-8')
            self.assertNotIn('private', path.read_text()); self.assertNotIn('old-media-url', path.read_text())
            latest = Episode('A', '01', 'renewed-media-url')
            self.assertIs(match_pin(read_pin(path,'scope'), [Episode('B','01','other'),latest], {}),latest)
            with self.assertRaises(ValueError): read_pin(path, 'different')
            with self.assertRaises(ValueError): match_pin(pin, [Episode('A','02','other')], {})

    def test_exact_fingerprint_does_not_fall_back_to_a_different_play_id(self):
        expected = Episode('A', '01', 'original-signed-url')
        existing = Episode('A', '01', 'other-signed-url')
        hashes = selection_fingerprint(expected)
        row = {}
        self.assertIs(match_exact_selection(hashes, [existing, expected], row), expected)
        self.assertEqual(row, {'line': 'A', 'selected': [hashes]})
        mismatch = {}
        with self.assertRaises(ExactSelectionMissing):
            match_exact_selection(hashes, [existing], mismatch)
        self.assertEqual(mismatch, {'same_line_and_episode_count': 1})
        self.assertNotIn('original-signed-url', json.dumps(row))

    def test_opaque_ids_urls_and_folders_not_saved(self):
        for item in ({'vod_id':'https://example.test/a'}, {'vod_id':'opaque'}, {'vod_id':'12','vod_tag':'folder'}):
            self.assertIsNone(make_pin('scope',item,Episode('a','1','x'),0))


class AuditConfigurationTests(unittest.TestCase):
    def test_configuration_channel_skips_catalog_and_playback(self):
        for name in ('配置中心', '⚙ 配置 | 中心[jar]', '夸克网盘配置', '配置接口完全免费'):
            with self.subTest(name=name), patch('audit_analyzer_playback.analyzer.analyze') as analyze:
                channel = SimpleNamespace(name=name, key='fixture', kind='JAR/DEX')
                result = audit(1, channel, SimpleNamespace(replay_pin={'item_id': 1}), 1, 1)
                self.assertEqual(result['disposition'], 'cloud_login_config')
                self.assertEqual(result['samples'], [])
                analyze.assert_not_called()


class AuditBudgetTests(unittest.TestCase):
    def test_large_native_log_preserves_start_and_recent_failure(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            content = (b'Spider warm stage=carrier ok=1 elapsed_ms=2.00\n' +
                       b'unrelated log line\n' * 80_000 + b'WinHTTP status=502 bytes=12\n')
            log.write_bytes(content)
            offset, events = read_evidence(log, 0)
            self.assertEqual(offset, len(content))
            self.assertEqual(events, ['Spider warm stage=carrier ok=1 elapsed_ms=2.00',
                                      'WinHTTP status=502 bytes=12'])
            self.assertEqual(read_evidence(log, offset), (offset, []))

    def test_transport_failure_survives_busy_spider_log(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            transport = 'WinHTTP transport error=12002 phase=headers elapsed_ms=800.000'
            log.write_text(''.join(f'WinHTTP status=200 bytes={index}\n' for index in range(32))
                           + transport + ' endpoint=private.invalid/path?token=secret\n', encoding='utf-8')
            _, events = read_evidence(log, 0)
            self.assertEqual(len(events), 16)
            self.assertIn(transport, events)
            self.assertNotIn('secret', '\n'.join(events))

    def test_http_application_evidence_only_keeps_status_code_and_length(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            log.write_text(
                '[0][DEBUG][123][net_crypto] OkHttp GET endpoint=example.invalid path_sha256=abc '
                'query_names=none headers=cookie request_bytes=0 request_sha256=aaa status=200 '
                f'response_bytes=298 response_sha256={"0" * 64} response_shape=code:number,msg:string '
                'response_meta=code=419,msg_bytes=12,msg=private-credential elapsed_ms=100\n', encoding='utf8')
            self.assertEqual(read_evidence(log, 0)[1], ['OkHttp HTTP 200 JSON code=419 bytes=298'])

    def test_init_check_scoped_to_session_and_warm_call(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            prefix = ('[net_crypto] OkHttp POST endpoint=private.invalid status=200 '
                      f'response_bytes=59 response_sha256={"a" * 64} response_shape=')
            def append(fields, meta):
                with log.open('a', encoding='utf8') as stream:
                    stream.write(f'{prefix}{fields} response_meta={meta} elapsed_ms=2\n')
            append('challenge_id:string,success:bool', 'success=false')
            append('success:bool', 'success=false')  # unrelated response
            append('success:bool,challenge_id:string', 'success=true')
            session = SimpleNamespace(call=lambda *_: (True, '{"list":[]}'))
            probe = Probe(session, log, 1, ())
            stage, _ = probe.call('__warm__', [])
            self.assertEqual(stage['状态'], '通过')
            self.assertEqual(stage['初始化校验观测'], 'OkHttp 校验响应 通过 1 次，拒绝 1 次')
            append('code:number,success:bool', 'success=false,code=419')
            stage, _ = probe.call('categoryContent', [])
            self.assertIn('419', stage['原因'])
            self.assertIn('拒绝 1 次', stage['原因'])
            self.assertNotIn('private.invalid', str(stage))
            stage, _ = probe.call('__warm__', [])
            self.assertNotIn('初始化校验观测', stage)
            append('code:number', 'code=419')
            stage, _ = probe.call('categoryContent', [])
            self.assertNotIn('校验', stage['原因'])

    def test_empty_catalog_with_application_error_is_reported_once(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            event = ('[net_crypto] OkHttp GET endpoint=fixture status=200 response_bytes=298 '
                     f'response_sha256={"0" * 64} response_shape=code:number '
                     'response_meta=code=419 elapsed_ms=1\n')
            log.write_text(event, encoding='utf8')
            session = SimpleNamespace(call=lambda *_: (True, '{"list":[]}'))
            probe = Probe(session, log, 1, ())
            failed, doc = probe.call('categoryContent', [])
            self.assertEqual(failed['状态'], '失败')
            self.assertIn('419', failed['原因'])
            self.assertIsNone(doc)
            ordinary, doc = probe.call('categoryContent', [])
            self.assertEqual(ordinary['状态'], 'JSON')
            self.assertEqual(doc, {'list': []})
            with log.open('a', encoding='utf8') as stream:
                stream.write(event)
            session.call = lambda *_: (True, '{"class":[{"type_id":"1"}]}')
            usable, doc = probe.call('homeContent', [])
            self.assertEqual(usable['状态'], 'JSON')
            self.assertEqual(doc['class'][0]['type_id'], '1')

    def test_catalog_fingerprints_are_order_independent_and_do_not_expose_ids(self):
        def collect_ids(order):
            def analyze(channel, args, folder, report, progress, check_cancel):
                entries = [{'vod_id': key, 'vod_name': 'Fixture'} for key in order]
                progress('content', ('Home', [{'list': entries}]))
            channel = SimpleNamespace(name='Fixture', key='fixture', kind='JAR/DEX')
            options = SimpleNamespace(audit_fingerprints=(), audit_catalog_ids=True)
            with patch('audit_analyzer_playback.analyzer.analyze', analyze):
                return audit(1, channel, options, 0, 1)['catalog']['Home']

        original = collect_ids(['opaque-secret', '2', '2'])
        self.assertEqual(original['items'], 3)
        self.assertEqual(original['id_sets'][0]['count'], 2)
        self.assertEqual(original, collect_ids(['2', '2', 'opaque-secret']))
        self.assertNotEqual(original, collect_ids(['2', '2', 'different']))
        self.assertNotIn('opaque-secret', json.dumps(original))

    def test_catalog_timeout_retains_last_phase_when_no_stage_finished(self):
        def stop_during_load(channel, args, folder, report, progress, check_cancel):
            progress('phase', '读取 JAR / DEX')
            progress('phase', 'DLL 加载与初始化')
            raise AnalysisCancelled('channel budget exhausted')

        channel = SimpleNamespace(name='Fixture', key='fixture', kind='JAR/DEX')
        args = SimpleNamespace(audit_fingerprints=())
        with patch('audit_analyzer_playback.analyzer.analyze', stop_during_load):
            result = audit(1, channel, args, 1, 1)
        self.assertTrue(result['budget_exhausted'])
        self.assertEqual(result['budget_phase'], 'DLL 加载与初始化')
        self.assertEqual(result['stages'], [])


class MediaProbeTests(unittest.TestCase):
    def test_original_checks_both_ranges_and_redacts_headers(self):
        doc = {'url': 'https://dl-test.drive.quark.cn/movie?private', 'tvbox_resolver': 'mutThread',
               'header': {'Cookie': 'private'}, 'parse': 0, 'jx': 0}
        with patch('source_media_probe.build_opener') as opener, patch('source_media_probe.probe_range') as seek:
            for bad in (dict(doc, url='https://drive.quark.cn.example.com/movie'), dict(doc, tvbox_resolver='')):
                self.assertEqual(probe_original('quark', bad, lambda: None)['状态'], '未执行')
            opener.assert_not_called()
            response = opener.return_value.open.return_value.__enter__.return_value
            response.status = 206
            response.headers = {'Content-Range': 'bytes 0-65535/200000'}
            response.read.return_value = b'0000ftyp' + bytes(65528)
            seek.return_value = ({'http': 206}, 200000)
            result = probe_original('quark', doc, lambda: None)
            self.assertEqual(result['状态'], '通过')
            self.assertNotIn('private', str(result))
            self.assertEqual(seek.call_args.args[2:4], (100000, 65536))
            seek.return_value = ({'http': 206}, 300000)
            self.assertEqual(probe_original('quark', doc, lambda: None)['状态'], '未确认')
            response.read.return_value = bytes(65536)
            seek.return_value = ({'http': 206}, 200000)
            self.assertEqual(probe_original('quark', doc, lambda: None)['状态'], '未确认')
            with self.assertRaises(AnalysisCancelled):
                probe_original('quark', doc, lambda: (_ for _ in ()).throw(AnalysisCancelled()))

    def test_cpu_limit_never_replaces_dll_failure_with_public_manifest(self):
        import base64
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.timeout = 5
        relay.session = SimpleNamespace(call=lambda *_: (False, 'Spider proxy CPU limit exceeded.'))
        target = 'https://media.example.test/show.m3u8?sig=PRIVATE'
        def entry(value):
            encoded = base64.urlsafe_b64encode(value.encode()).decode().rstrip('=')
            return 'http://localhost:9978/proxy?do=x&url=' + encoded

        check = lambda: None
        with patch('source_media_probe.probe_public', return_value={'状态': '通过'}) as supplement:
            result = probe_public({'url': entry(target), 'header': {'Referer': 'PRIVATE'}}, check, native_relay=relay)
            self.assertEqual(result['结果'], 'native_proxy_cpu_limit')
            self.assertEqual(result['状态'], '失败')
            self.assertNotIn('PRIVATE', json.dumps(result))
            supplement.assert_not_called()
            for wrapper in (entry('http://localhost/a.m3u8'), entry('https://media.quark.cn/a.m3u8'),
                            entry('https://example.test/a.ts'), entry(target) + '&headers=PRIVATE',
                            entry(target) + '&url=PRIVATE', entry(target) + '%'):
                probe_public({'url': wrapper}, check, native_relay=relay)
            relay.session = SimpleNamespace(call=lambda *_: (False, 'Empty Spider proxy response after HTTP 401'))
            probe_public({'url': entry(target)}, check, native_relay=relay)
            supplement.assert_not_called()

    def test_native_budget_failure_is_reported_without_dex_details(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.timeout = 5
        for reason, expected in (('CPU 时间超过上限（25000 ms）', 'native_proxy_cpu_limit'),
                                 ('指令数超过上限，', 'native_proxy_instruction_limit'),
                                 ('unknown', 'native_proxy_failed')):
            message = proxy_failure(('PRIVATE：' + reason + 'PRIVATE').encode())
            relay.session = SimpleNamespace(call=lambda *_: (False, message))
            result = probe_public({'url': 'http://localhost:9978/proxy?do=x'}, lambda: None, native_relay=relay)
            self.assertEqual(result['结果'], expected)
            self.assertNotIn('PRIVATE', json.dumps(result))

    def test_alternate_tls_port_only_for_native_media_segments(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        base = f'http://127.0.0.1:{relay.port}/proxy?do=x'
        scope = NativeProbeScope(relay, base)
        media = 'https://example.test:444/movie.ts'
        manifest = ('#EXTM3U\n#EXT-X-KEY:METHOD=AES-128,URI="https://example.test:444/PRIVATE"\n'
                    '#EXTINF:10,\n' + media)
        rewritten = relay.playlist(manifest, base, {}, origin(base), scope)
        self.assertNotIn(b'PRIVATE', rewritten)
        self.assertIn(b'METHOD=AES-128', rewritten)
        self.assertEqual([route[0] for route in relay.routes.values()], [media])
        self.assertFalse(scope(media))
        for parent, text in (('https://example.test/master', '#EXTM3U\n#EXTINF:1,\n' + media),
                             (base, '#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=42\n' + media)):
            with self.assertRaises(ValueError):
                relay.playlist(text, parent, {}, origin(parent), scope)
        for target in ('http://example.test:444/movie.ts', 'https://127.0.0.1:444/movie.ts',
                       'https://media.quark.cn:444/movie.ts', 'https://example.test:444/movie.m3u8'):
            self.assertFalse(scope.native_segment(target))

    def test_media_timeout_matches_native_worker_only_on_native_routes(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.session = object()
        relay.timeout = 45
        for url, expected in ((f'http://127.0.0.1:{relay.port}/proxy?do=x', 47),
                              ('https://example.test/1.ts', 12)):
            with patch('source_media_probe.build_opener') as opener:
                opener.return_value.open.side_effect = TimeoutError('PRIVATE')
                result = probe_media(relay, url, {}, lambda: None, scope=lambda _: True)
                self.assertEqual(result, ('media_timeout', []))
                self.assertEqual(opener.return_value.open.call_args.kwargs['timeout'], expected)

    def test_proxy_failure_redacts_private_fields(self):
        for message, expected in (
            ('PRIVATE.proxyInvoke: no compatible payload proxy(Map)', 'Spider proxy payload entry unavailable.'),
            ('PRIVATE.proxyInvoke: Spider payload has no ProxyOrigin.proxy(Map)', 'Spider proxy payload entry unavailable.'),
            ('Spider method not found: PRIVATE', 'Spider proxy method not found.'),
            ('proxy response PRIVATE', 'Invalid Spider proxy response.'),
            ('未捕获 Java 异常：Ljava/lang/IllegalStateException; PRIVATE',
             'Spider proxy Java exception: IllegalStateException'),
            ('Spider 返回空结果，期间收到 HTTP 403', 'Empty Spider proxy response after HTTP 403'),
            ('HTTP 403 https://example.test/PRIVATE', 'Spider proxy call failed.'),
        ):
            self.assertEqual(proxy_failure(message.encode()), expected)

    def test_nested_proxy_uses_same_session_and_restores_opener(self):
        import base64
        calls = []

        def respond(method, args, timeout):
            calls.append((method, args[0]['part']))
            data = [b'#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=42\nhttp://localhost:8964/proxy?do=x&part=2\n',
                    b'#EXTM3U\n#EXTINF:1,\n/proxy?do=x&part=3\n', b'0000ftypisom'][len(calls) - 1]
            mime = 'application/vnd.apple.mpegurl' if data.startswith(b'#') else 'video/mp4'
            return True, dict(status=200, mime=mime, headers={}, body=base64.b64encode(data))

        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        previous = relay.scoped_opener
        doc = {'url': 'http://127.0.0.1:9978/proxy?do=x&part=1&data=PRIVATE'}
        self.assertEqual(probe_public(doc, lambda: None, native_relay=relay)['状态'], '未执行')
        relay.session = SimpleNamespace(call=respond)
        relay.timeout = 5
        with patch.object(relay, 'remote_response') as remote:
            result = probe_public(doc, lambda: None, native_relay=relay)
            remote.assert_not_called()
        self.assertEqual(calls, [('__playback_proxy__', str(n)) for n in range(1, 4)])
        self.assertTrue(result['原生代理'])
        self.assertEqual(result['状态'], '通过')
        self.assertNotIn('PRIVATE', json.dumps(result))
        self.assertIs(relay.scoped_opener, previous)

    def test_native_out_of_scope_child_is_not_an_upstream_failure(self):
        import base64
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.timeout = 5
        body = b'#EXTM3U\n#EXTINF:1,\nhttps://example.test:444/PRIVATE\n'
        response = dict(status=200, mime='application/vnd.apple.mpegurl', headers={}, body=base64.b64encode(body))
        relay.session = SimpleNamespace(call=lambda *_: (True, response))
        with patch.object(relay, 'remote_response') as remote:
            result = probe_public({'url': 'http://localhost:9978/proxy?do=x'}, lambda: None, native_relay=relay)
            remote.assert_not_called()
        self.assertEqual(result['状态'], '未确认')
        self.assertEqual(result['结果'], 'manifest_child_out_of_scope')
        self.assertNotIn('PRIVATE', json.dumps(result))

    def test_proxy_rejects_unrelated_nested_actions_and_external_parent(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        base = f'http://127.0.0.1:{relay.port}/proxy?do=x'
        for child in ('http://localhost:8964/proxy?do=y', '/proxy?do=x&do=y', '/proxy',
                      'http://localhost:8888/proxy?do=x', '/other?do=x'):
            with self.assertRaises(ValueError):
                relay.playlist('#EXTM3U\n' + child, base, {}, origin(base))
        external = 'https://example.test/movie.m3u8'
        with self.assertRaises(ValueError):
            relay.playlist('#EXTM3U\n' + base, external, {}, origin(external))
        self.assertFalse(relay.routes)

    def test_public_media_rejects_private_headers_and_nonpublic_targets(self):
        from urllib.request import Request
        redirect = PublicMediaRedirect()
        headers = {'Cookie': 'PRIVATE', 'Origin': 'PRIVATE', 'Referer': 'https://example.test/PRIVATE',
                   'User-Agent': 'fixture'}
        source = 'https://example.test/video'
        req = Request(source, headers=headers)
        with patch('source_media_probe.PlaybackRelay') as relay:
            for url in ('http://localhost/a', 'https://127.0.0.1/a', 'https://media.quark.cn/a',
                        'https://video.aliyundrive.net/media', 'https://d.baidupcs.com/file',
                        'https://example.test:444/a', 'file:///a'):
                self.assertIsNone(redirect.redirect_request(req, None, 302, '', {}, url))
            self.assertEqual(probe_public({'url': source, 'header': headers}, lambda: None)['状态'], '未执行')
            relay.assert_not_called()
        redirected = redirect.redirect_request(req, None, 302, '', {}, 'https://media.example.test/v')
        self.assertEqual(redirected.headers, {'User-agent': 'fixture'})

    def test_encrypted_segment_does_not_count_as_verified_media_or_fetch_keys(self):
        from email.message import Message
        from io import BytesIO

        class Body(BytesIO):
            status = 200
            headers = Message()

        relay = SimpleNamespace(register=lambda url, headers: url, port=9090)
        for method, expected in [('AES-128', 'hls_key_declared_unverified'), ('NONE', 'media_bytes')]:
            manifest = (f'#EXTM3U\n#EXT-X-KEY:METHOD={method},URI="PRIVATE"\n'
                        'http://127.0.0.1:9090/stream/seg.ts\n').encode()
            with patch('source_media_probe.build_opener') as opener:
                opener.return_value.open.side_effect = [Body(manifest), Body(b'0000ftypisom')]
                outcome, steps = probe_media(relay, 'http://127.0.0.1:9090/test', {}, lambda: None)
                self.assertEqual(outcome, expected)
                self.assertEqual(opener.return_value.open.call_count, 2)
                self.assertNotIn('PRIVATE', json.dumps(steps))

    def test_preview_scope_and_provider_checked_before_any_request(self):
        with patch('source_media_probe.PlaybackRelay') as relay:
            for provider, url in [('uc', 'https://video.quark.cn/a'), ('quark', 'https://notquark.cn/a'),
                                  ('quark', 'https://video.quark.cn:444/a'), ('quark', 'http://video.quark.cn/a'),
                                  ('quark', 'https://video.quark.cn.example.test/a')]:
                result = probe_preview(provider, {'url': url}, lambda: None)
                self.assertEqual(result['状态'], '未执行')
            relay.assert_not_called()

    def test_preview_redacts_errors_headers_and_content_type(self):
        doc = {'url': 'https://video.quark.cn/a?token=PRIVATE', 'header': {'Cookie': 'PRIVATE'}}
        with patch('source_media_probe.PlaybackRelay') as relay, patch('source_media_probe.probe_media') as read:
            read.return_value = ('media_bytes', [{'http': 206, 'bytes': 65536, 'mime': 'PRIVATE'}])
            result = probe_preview('quark', doc, lambda: None)
            self.assertIs(read.call_args.kwargs['scope'], quark_preview_url)
            self.assertEqual(result['状态'], '通过')
            self.assertEqual(result['请求'], [{'http': 206, 'bytes': 65536}])
            self.assertNotIn('PRIVATE', json.dumps(result))
            read.side_effect = OSError('PRIVATE')
            result = probe_preview('quark', doc, lambda: None)
            self.assertEqual(result['状态'], '失败')
            self.assertNotIn('PRIVATE', json.dumps(result))
            read.side_effect = AnalysisCancelled()
            with self.assertRaises(AnalysisCancelled):
                probe_preview('quark', doc, lambda: None)
            self.assertEqual(relay.return_value.close.call_count, 3)

    def test_hashes_only_recognized_prefix_and_does_not_store_body(self):
        from email.message import Message
        from io import BytesIO

        class Body(BytesIO):
            status = 200
            headers = Message()

        relay = SimpleNamespace(register=lambda url, headers: url)
        body = b"\0\0\0\x18ftypisom" + b"a" * 100
        for data, expected in ((body, 'media_bytes'), (b'{"reason":"missing"}', 'non_media_response')):
            with self.subTest(outcome=expected), patch('source_media_probe.build_opener') as opener:
                opener.return_value.open.return_value = Body(data)
                outcome, steps = probe_media(relay, 'http://127.0.0.1/test', {}, lambda: None)
                self.assertEqual(outcome, expected)
                if expected == 'media_bytes':
                    self.assertEqual(steps[0]['prefix_sha256'], hashlib.sha256(body).hexdigest())
                else:
                    self.assertNotIn('prefix_sha256', steps[0])
                self.assertNotIn('ftypisom', json.dumps(steps))
