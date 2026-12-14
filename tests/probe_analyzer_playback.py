"""Local regression for the desktop playback and shared cloud-cache paths."""

import argparse
import base64
import io
import json
import os
import subprocess
import sys
import tempfile
import threading
import unittest
import wave
from contextlib import contextmanager
from email.message import Message
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch
from urllib.error import HTTPError
from urllib.parse import parse_qs, urlencode, urlsplit
from urllib.request import Request, urlopen

from analyze_source import (AnalysisCancelled, Probe, analysis_exit_code, cause, cloud_line_input, cloud_line_samples, cloud_preview_sample,
                            compare_stage, detail_samples, episodes, load_cloud_cookies, read_evidence,
                            resolve_dll_playback, resolve_reference_playback, run_playback, scrub, warm_native)
from source_cloud_login import (ALIYUN_ORIGIN, CloudCache, authenticated_reply, browser_session_changed, cloud_provider,
                                playback_cookie_header, process_cloud_queue, provider_cookies,
                                read_aliyun_session, verify_aliyun_session, wait_for_cloud_save)
from source_cloud_transfer import FOLDER, QuarkOriginalSource, QuarkTransfer, TransferError, preview_url, quark_episode, quark_original_handoff
from source_inventory import Channel, discover
from source_playback import (CatalogChoice, MagnetPlaybackError, PlaybackAuthError, PlaybackRelay, episode_list, item_can_play,
                             launch_potplayer, locate_potplayer, player_source, recover_acceleration_proxy,
                             webpage_playback_source)
from source_probe_runtime import NativeEngine, Session
from source_uc_playback import UcPlayback, uc_episode
from source_reference import HttpType4


FIXTURE_COOKIE = dict(name='__puus', value='test-session', domain='.quark.cn', path='/api', expires=-1)
ALIYUN_FIXTURE = {'token': json.dumps({'access_token': 'fixture-access', 'refresh_token': 'fixture-refresh'}),
                  'cna': 'fixture-device'}


@contextmanager
def http_fixture(reply):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            code, headers, body = reply(self.path, self.headers)
            self.send_response(code)
            for name, value in headers.items():
                self.send_header(name, value)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, kwargs={'poll_interval': .02})
        thread.start()
        try:
            yield f'http://127.0.0.1:{server.server_port}'
        finally:
            server.shutdown()
            thread.join()


class AnalyzerPlaybackTests(unittest.TestCase):
    def test_default_dll_prefers_explicit_then_published_then_packaged(self):
        import analyze_source as analyzer
        with tempfile.TemporaryDirectory() as temp, patch.dict(os.environ, {'TVBOX_DLL': ''}):
            root = Path(temp)
            packaged = root / 'portable' / 'TVBoxCore.dll'
            published = root / 'build/oneclick-release/bin/TVBoxCore.dll'
            override = root / 'explicit.dll'
            with patch.object(analyzer, 'ROOT', root), patch.object(analyzer, 'BUNDLED_DLL', packaged):
                for path in (packaged, published, override):
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.touch()
                    if path == override:
                        os.environ['TVBOX_DLL'] = str(override)
                    self.assertEqual(analyzer.find_default_dll(), path)

    def test_magnet_is_reported_without_exposing_the_upstream_link(self):
        link = 'magnet:?xt=urn:btih:fixture-only'
        for reply in ({'url': link, 'parse': 0}, {'url': link.upper(), 'parse': 1}):
            with self.assertRaises(MagnetPlaybackError) as failure:
                player_source(reply)
            self.assertNotIn('fixture-only', str(failure.exception).lower())

    def test_legacy_proxy_probe_port_rewrites_only_native_route(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        query = '?do=proxy&type=hls&url=https%3A%2F%2Fexample.test%2Fmaster.m3u8'
        for port in (9978, 8964):
            mapped = relay.rewrite_native_proxy(f'http://localhost:{port}/proxy{query}')
            self.assertEqual(mapped, f'http://127.0.0.1:{relay.port}/proxy{query}')
            self.assertTrue(relay.is_native(mapped))
            for foreign in (f'http://example.test:{port}/proxy{query}',
                            f'http://127.0.0.1:{port}/other{query}',
                            f'https://127.0.0.1:{port}/proxy{query}',
                            f'http://127.0.0.1:{port + 1}/proxy{query}'):
                self.assertEqual(relay.rewrite_native_proxy(foreign), foreign)

    def test_public_playback_only_for_native_non_raw_analysis(self):
        for native, raw, enabled in [(True, False, True), (True, True, False), (False, False, False)]:
            probe = Mock()
            probe.call.return_value = ({'状态': '通过'}, None)
            args = SimpleNamespace(cache_dir=None, timeout=1, native_only=native, raw_spider=raw)
            warm_native(probe, args, Path('.'), {}, {}, '', [], None, None, Mock())
            _, options = probe.call.call_args.args
            for option in ('public_playback_fallback', 'normalize_catalog_json'):
                self.assertEqual(options[-1].get(option), '1' if enabled else None)

    def test_catalog_warm_receives_proxy_without_changing_cloud_config(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        probe = Mock()
        probe.call.return_value = ({'状态': '通过'}, None)
        folder = Path('catalog-fixture')
        config = {'sites': [{'key': 'probe', 'api': 'csp_Fixture', 'ext': '{"Cloud-drive":""}'}]}
        warm_native(probe, SimpleNamespace(cache_dir=folder, timeout=1), folder,
                    {'载体': {'SHA256': 'fixture'}}, config, config['sites'][0]['ext'], [], None, None,
                    lambda: None, proxy_relay=relay)
        method, args = probe.call.call_args.args
        self.assertEqual(method, '__warm__')
        self.assertIs(args[0], config)
        self.assertEqual(args[-1], {'cloud_cookies': [], 'proxy_port': relay.port,
                                    'proxy_probe_port': 9978, 'proxy_probe_ports': (9978, 8964)})

    def test_extensionless_segment_route_only_for_plain_hls(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        base = 'https://example.test/video.m3u8'
        for tag in ('', '#EXT-X-MAP:URI="init"', '#EXT-X-BYTERANGE:1024@0', '#EXT-X-KEY:METHOD=AES-128,URI="key"'):
            with self.subTest(tag=tag):
                manifest = f'#EXTM3U\n{tag}\n#EXTINF:4,\nsegment?part=1\n'
                rewritten = relay.playlist(manifest, base, {}, 'https://example.test').decode()
                segment_path = urlsplit(rewritten.splitlines()[-1]).path
                self.assertEqual(segment_path.endswith('.ts'), not tag)

    def test_evidence_keeps_missing_runtime_methods_after_many_http_events(self):
        missed = '未实现的内置方法：Ljava/lang/String;->chars()Ljava/util/stream/IntStream;'
        native = 'native method is not implemented: Lexample/Fixture;->decode([B)Ljava/lang/String;'
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            events = [f'WinHTTP status=200 bytes={i}' for i in range(20)]
            events += [missed, f'{missed} https://example.test/?token=secret-test', native]
            log.write_text('\n'.join(events), encoding='utf-8')
            offset, evidence = read_evidence(log, 0)
            self.assertEqual(evidence[-2:], [missed, native])
            self.assertEqual(len(evidence), 16)
            self.assertEqual(read_evidence(log, offset), (offset, []))

    def test_guest_process_diagnostics_only_keep_command_kind(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            line = '[java] Guest Runtime.exec unavailable kind='
            log.write_text(line + 'shell PRIVATE\n' + line + 'unknown PRIVATE\n', 'utf8')
            self.assertEqual(read_evidence(log, 0)[1], ['Android 进程启动不可用：shell'])

    def test_registration_error_does_not_log_provider_keys(self):
        for data in ('{"response_key":"session-secret","keys":"key-material"}',
                     '{"keys":"key-material","response_key":"session-secret"}'):
            with self.subTest(data=data):
                redacted = scrub('Registration failed: {"code":403,"data":' + data + '}')
                self.assertIn('"code":403', redacted)
                self.assertNotIn('session-secret', redacted)
                self.assertNotIn('key-material', redacted)

    def test_subscription_play_flags_are_passed_to_both_runtime_adapters(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            site = {'key': 'fixture', 'type': 3, 'api': 'csp_Fixture'}
            child = root / 'child.json'
            child.write_text(json.dumps({'flags': [' child ', None, 'second'], 'sites': [site]}), encoding='utf-8')
            standalone = root / 'legacy.json'
            standalone.write_text(json.dumps({'sites': [site]}), encoding='utf-8')
            config = root / 'config.json'
            config.write_text(json.dumps({'flags': ['root'], 'sites': [site], 'urls': [
                {'name': 'child', 'url': str(child)}, {'name': 'legacy', 'url': str(standalone)}]}), encoding='utf-8')
            channels, issues, _ = discover(str(config), 1, 3, 5)
        self.assertEqual(issues, [])
        self.assertEqual([channel.vip_flags for channel in channels], [('root',), ('child', 'second'), ()])
        item = {'vod_play_url': '01$test-id', 'vod_play_from': 'fixture-line'}
        for native in (True, False):
            probe = Mock()
            probe.call.return_value = ({'状态': 'JSON'}, {'url': 'https://example.test/video.mp4'})
            request = item, lambda choices: choices[0]
            flags = ','.join(channels[1].vip_flags)
            if native:
                resolve_dll_playback(probe, request, Mock(), Mock(), flags)
            else:
                resolve_reference_playback(probe, 'ext', request, Mock(), Mock(), vip_flags=flags)
            values = ['fixture-line', 'test-id', 'child,second']
            probe.call.assert_called_once_with('playerContent', values if native else ['ext', *values])

    def test_catalog_folder_opens_categories_before_detail(self):
        probe = Mock()
        url = 'https://example.test/live.flv'
        documents = {
            ('categoryContent', ('root', '1', 1, '{}')): {'list': [{'vod_tag': 'folder', 'vod_id': 'nested'},
                                                                  {'vod_tag': 1, 'vod_id': 'root'}]},
            ('categoryContent', ('nested', '1', 1, '{}')): {'list': [{'vod_id': 'clip', 'vod_name': 'Live'}]},
            ('detailContent', ('clip',)): {'list': [{'vod_play_from': 'live', 'vod_play_url': 'Live$' + url}]},
            ('playerContent', ('live', url, '')): {'url': url},
        }
        probe.call.side_effect = lambda method, args: ({'状态': 'JSON'}, documents[method, tuple(args)])
        choose = Mock(side_effect=lambda options: options[0])
        self.assertEqual(resolve_dll_playback(probe, ({'vod_tag': '1', 'vod_id': 'root'}, choose),
                                          Mock(), Mock()), (url, {}))
        self.assertEqual(choose.call_args_list[0].args[0], [CatalogChoice('目录', '播放', 'nested')])
        self.assertEqual([call.args[0] for call in probe.call.call_args_list],
                         ['categoryContent', 'categoryContent', 'detailContent', 'playerContent'])

    def test_playback_page_result_is_resolved_before_relay(self):
        document = {'url': 'https://example.test/watch', 'parse': 1, 'jx': 0}
        source = ('https://media.example.test/v.m3u8', {'referer': document['url']})
        probe = Mock()
        probe.call.return_value = ({'状态': 'JSON'}, document)
        item = {'vod_play_url': '01$opaque-id'}
        check_cancel = Mock()
        with patch('analyze_source.webpage_playback_source', return_value=source) as discover:
            self.assertEqual(resolve_reference_playback(probe, '', (item, lambda eps: eps[0]),
                                               Mock(), check_cancel), source)
        discover.assert_called_once_with(document, check_cancel)

    def test_webpage_resolution_ignores_explicit_auth_and_external_parsers(self):
        document = {'url': 'https://example.test/watch', 'parse': 1, 'jx': 0}
        for update in ({'code': 403}, {'msg': '请扫码登录'}, {'jx': 1}, {'parse': 0},
                       {'url': 'https://pan.quark.cn/s/fixture'}, {'url': 'http://127.0.0.1/watch'}):
            with self.subTest(update=update), patch('source_playback.player_source') as make_source:
                self.assertIsNone(webpage_playback_source({**document, **update}, Mock()))
                make_source.assert_not_called()

    def test_player_timeout_uses_verified_media_but_does_not_override_errors(self):
        probe = Mock()
        url = 'https://example.test/watch.php?file=signed%2Bvalue'
        row = {'vod_play_url': '01$' + url, 'header': {'Referer': 'https://example.test/'}}
        timeout = 'playerContent 超过 25 秒'

        def resolve():
            return resolve_reference_playback(probe, '', (row, lambda eps: eps[0]), Mock(), Mock())

        probe.call.return_value = {'状态': '失败', '原因': timeout}, None
        with patch('source_playback.build_opener') as build:
            opener = build.return_value
            opener.open.side_effect = [io.BytesIO(b'\x00\x00\x00\x14ftypisom'),
                                       io.BytesIO(b'<html>not media</html>')]
            self.assertEqual(resolve(), (url, {'Referer': 'https://example.test/'}))
            request = opener.open.call_args.args[0]
            self.assertEqual((request.full_url, request.get_header('Range')), (url, 'bytes=0-511'))
            with self.assertRaisesRegex(RuntimeError, timeout):
                resolve()
            opener.open.reset_mock()
            probe.call.return_value = {'状态': '失败', '原因': 'Spider 返回空结果，期间收到 HTTP 403'}, None
            with self.assertRaisesRegex(RuntimeError, 'HTTP 403'):
                resolve()
            opener.open.assert_not_called()
            probe.call.return_value = {'状态': '失败', '原因': timeout}, None
            with self.assertRaisesRegex(RuntimeError, timeout):
                resolve_reference_playback(probe, '', ({'vod_play_url': '01$https://pan.quark.cn/s/fixture'},
                                  lambda eps: eps[0]), Mock(), Mock())
            opener.open.assert_not_called()

    def test_playback_auth_error_not_counted_as_valid_json(self):
        document = {'msg': '未扫码登录无法播放 fixture-secret', 'parse': 0, 'url': ''}
        with self.assertRaisesRegex(PlaybackAuthError, '该线路未授权') as error:
            player_source(document)
        self.assertNotIn('fixture-secret', str(error.exception))
        stages = []
        native = Mock()
        native.call.return_value = {'状态': 'JSON'}, document
        compare_stage('playerContent', {}, native, None, [], [], '', stages, Mock())
        self.assertEqual(stages[0]['DLL']['状态'], '失败')
        self.assertEqual(stages[0]['DLL']['返回状态'], 'JSON')
        with self.assertRaisesRegex(ValueError, '没有|未返回'):
            player_source({'url': ''})
        with self.assertRaisesRegex(ValueError, '第三方解析'):
            player_source({'url': 'https://example.test/clip.mp4', 'jx': 1})

    def test_direct_episode_fallback_retains_detail_headers(self):
        url = 'https://example.test/clip.MP4?sign=a%2Bb#t=2'
        selected = {'vod_id': 'search-item'}
        row = {'vod_play_url': '01$' + url, 'vod_play_from': 'media', 'header': {'Referer': 'https://example.test/'}}

        def call(method, args, _timeout):
            if method == 'detailContent':
                self.assertEqual(args, ['', 'search-item'])
                return True, json.dumps({'list': [row]})
            self.assertEqual((method, args), ('playerContent', ['', 'media', url, '']))
            return False, 'Spider method not found: playerContent(Ljava/lang/String;...)'

        def resolve(item, probe=None):
            return resolve_reference_playback(probe, '', (item, lambda episodes: episodes[0]), Mock(), Mock())

        self.assertEqual(resolve(selected, Probe(SimpleNamespace(call=call), None, 2, [], private=True)),
                         (url, {'Referer': 'https://example.test/'}))
        self.assertTrue(item_can_play({'vod_url': url}))
        self.assertEqual(resolve({'vod_url': url}), (url, {}))
        self.assertFalse(item_can_play({'url': 'https://example.test/watch?id=1'}))

        probe = Mock()
        for output, expected in (({'url': '', 'msg': '未登录'}, PlaybackAuthError), ({'url': '', 'parse': 1}, ValueError),
                                 ({'url': '', 'code': 403}, ValueError)):
            probe.call.return_value = {'状态': 'JSON'}, output
            with self.assertRaises(expected):
                resolve(row, probe)
        probe.call.return_value = {'状态': '失败', '原因': 'HTTP 403'}, None
        with self.assertRaisesRegex(RuntimeError, 'HTTP 403'):
            resolve(row, probe)
        probe.call.return_value = {'状态': 'JSON'}, {'url': 'https://example.test/resolved', 'header': {'User-Agent': 'fixture'}}
        self.assertEqual(resolve(row, probe), ('https://example.test/resolved', {'User-Agent': 'fixture'}))

    def test_unstarted_proxy_uses_encoded_original_manifest(self):
        manifest = 'https://example.test/影片 01.m3u8?sig=a%2Bb&x=1'
        expected = 'https://example.test/%E5%BD%B1%E7%89%87%2001.m3u8?sig=a%2Bb&x=1'
        result = {'url': 'http://127.0.0.1:-1/proxy?do=hls&url=' + manifest, 'parse': 0}
        probe = Mock()
        item = {'vod_play_url': '01$' + manifest}

        def resolve(reply, entry=item):
            probe.call.return_value = {'状态': 'JSON'}, reply
            return resolve_reference_playback(probe, '', (entry, lambda episodes: episodes[0]), Mock(), Mock())

        self.assertEqual(resolve(result), (expected, {}))
        self.assertEqual(player_source({'url': manifest}), (expected, {}))
        with self.assertRaisesRegex(ValueError, '第三方解析'):
            resolve({**result, 'parse': 1})
        with self.assertRaisesRegex(ValueError, '未启动'):
            resolve(result, {'vod_play_url': '01$opaque-id'})
        with self.assertRaises(ValueError):
            resolve({'url': 'http://example.test:-1/proxy', 'parse': 0})
        with self.assertRaises(ValueError):
            player_source({'url': 'https://example.test/hls.m3u8\r\nX-Forged: value'})

    def test_recovers_m3u8_proxy_and_its_embedded_headers(self):
        target = 'https://example.test/hls.m3u8?token=a%2Bb&n=2'
        embedded = base64.urlsafe_b64encode(json.dumps({'Referer': 'https://example.test/',
                                                       'User-Agent': 'embedded'}).encode()).decode().rstrip('=')
        proxy = 'http://127.0.0.1:-1/proxy?' + urlencode({'do': 'm3u8', 'url': target,
                                                      'headers': embedded, 'seg': 0})
        probe = Mock()
        item = {'vod_play_url': '01$opaque-id'}

        def resolve(reply):
            probe.call.return_value = {'状态': 'JSON'}, reply
            return resolve_reference_playback(probe, '', (item, lambda eps: eps[0]), Mock(), Mock())

        reply = {'url': proxy, 'header': {'user-agent': 'outer'}, 'parse': 0}
        self.assertEqual(resolve(reply), (target, {'referer': 'https://example.test/', 'user-agent': 'outer'}))
        legacy = base64.b64encode(b'User-Agent:fixture (Windows; Win64);Referer:https://example.test/').decode()
        legacy_proxy = 'http://127.0.0.1:-1/proxy?' + urlencode({'do': 'm3u8', 'url': target,
                                                             'headers': legacy, 'seg': 1})
        self.assertEqual(resolve({'url': legacy_proxy}),
                         (target, {'referer': 'https://example.test/', 'user-agent': 'fixture (Windows; Win64)'}))
        with self.assertRaisesRegex(ValueError, '第三方解析'):
            resolve({**reply, 'parse': 1})
        with self.assertRaises(PlaybackAuthError):
            resolve({**reply, 'msg': '未登录'})
        with self.assertRaisesRegex(ValueError, '未启动'):
            resolve({**reply, 'url': proxy + '&url=https%3A%2F%2Fexample.test%2Fbad.m3u8'})

    def test_recovers_spider_acceleration_proxy_with_headers(self):
        target = 'https://cdn.example.test/movie.mkv?sig=a%2Bb&n=2'
        encoded = urlencode({'url': target})
        proxy = 'http://127.0.0.1:8096/kaiser?' + encoded
        alt = 'http://localhost:2525/proxy?' + encoded + '&thread=8&size=1M&remove=true'
        headers = {'Referer': 'https://example.test/', 'User-Agent': 'fixture', 'Cookie': 'fixture=1'}
        row = {'url': ['原画', proxy, '其他', alt], 'header': json.dumps(headers), 'parse': 0}
        probe = Mock()
        probe.call.return_value = {'状态': 'JSON'}, row
        item = {'vod_play_url': '01$opaque-id'}
        progress = Mock()
        selected = (item, lambda episodes: episodes[0])
        self.assertEqual(resolve_reference_playback(probe, '', selected, progress, Mock()), (target, headers))
        progress.assert_called_with('phase', '恢复 Spider 加速代理上游地址')
        self.assertEqual(recover_acceleration_proxy({**row, 'url': alt}), (target, headers))
        self.assertIsNone(recover_acceleration_proxy(row, {8096}))
        self.assertEqual(resolve_reference_playback(probe, '', selected, Mock(), Mock(),
                                          protected_proxy_ports=(8096,)), (proxy, headers))
        for address in (proxy + '&do=pan', proxy + '&url=duplicate',
                        proxy.replace(':8096', ':1234'), proxy.replace('127.0.0.1', 'example.test'),
                        'http://127.0.0.1:8096/proxy?' + urlencode({'url': 'http://127.1/private'})):
            with self.subTest(address=address):
                self.assertIsNone(recover_acceleration_proxy({**row, 'url': address}))
        for failure in ({'parse': 1}, {'code': 403}, {'msg': '未授权'}):
            self.assertIsNone(recover_acceleration_proxy({**row, **failure}))

    def test_quality_array_and_bili_progressive_fallback(self):
        direct = 'https://www.example.test/clip.mp4'
        self.assertEqual(player_source({'url': ['high', direct], 'header': {'User-Agent': 'fixture'}}),
                         (direct, {'User-Agent': 'fixture'}))
        proxy = 'http://127.0.0.1:-1/proxy?do=bili&aid=123&cid=456&type=mpd'
        target = 'https://fixture.bilivideo.com/clip.mp4'
        probe = Mock()
        probe.call.return_value = {'状态': 'JSON'}, {'url': ['high', proxy], 'header': {'Cookie': 'must-not-forward'}}
        item = {'vod_play_url': '01$opaque-id'}
        responses = [{'code': 0, 'data': {'durl': [{'url': target}, {'url': target}]}},
                     {'code': 0, 'data': {'durl': [{'url': target}]}}]
        with patch('source_playback.build_opener') as build:
            opener = build.return_value
            opener.open.side_effect = [io.BytesIO(json.dumps(response).encode()) for response in responses]
            url, headers = resolve_reference_playback(probe, '', (item, lambda eps: eps[0]), Mock(), Mock())
        self.assertEqual(url, target)
        self.assertNotIn('Cookie', headers)
        for call, quality in zip(opener.open.call_args_list, ('64', '32'), strict=True):
            request = call.args[0]
            parts = urlsplit(request.full_url)
            self.assertEqual(parts.hostname, 'api.bilibili.com')
            self.assertEqual(parse_qs(parts.query)['qn'], [quality])
            self.assertNotIn('Cookie', request.headers)

    def test_native_dispatch_never_uses_reference_or_cloud_resolvers(self):
        from analyze_source import analyze
        from source_inventory import Channel
        args = SimpleNamespace(native_only=True, reuse_cloud_cookies=True, source_ext='', class_name='',
                               dll=Path(__file__), timeout=2, cache_dir=None, jar='')
        item = {'vod_id': 'https://www.guangyapan.com/s/share', 'vod_play_url': '01$https://example.test/a.mp4'}
        for kind in ('JAR/DEX', 'CMS', 'HTTP'):
            channel = Channel((), '', {'type': 3, 'api': 'https://example.test/api'}, '', direct_kind=kind)
            report = {'阶段': [], '频道': {}, '说明': []}
            relay = Mock(cloud_cookies=[])
            def prepare(*values):
                values[4]['格式'] = 'DEX JAR'
                return Path(__file__), {}
            with (self.subTest(kind=kind), patch('analyze_source.prepare_jar', side_effect=prepare),
                  patch('analyze_source.Session') as factory, patch('analyze_source.warm_native') as warm,
                  patch('analyze_source.resolve_reference_playback') as reference,
                  patch('analyze_source.GuangyaTransfer') as transfer,
                  patch('analyze_source.webpage_playback_source') as webpage):
                warm.return_value = {'状态': '通过'}, None
                session = factory.return_value
                session.call.return_value = True, json.dumps({'url': 'https://example.test/watch', 'parse': 1})
                with self.assertRaisesRegex(ValueError, '第三方解析'):
                    analyze(channel, args, Path('.'), report, Mock(), Mock(),
                            playback=(item, lambda entries: entries[0]), relay=relay)
                session.call.assert_called_once_with('playerContent', ['', 'https://example.test/a.mp4', ''], 2)
                reference.assert_not_called()
                transfer.assert_not_called()
                webpage.assert_not_called()
                session.close.assert_called_once()

    def test_dll_owns_preview_and_tool_does_not_issue_a_second_call(self):
        row = {'vod_play_from': '夸克原畫#01$$$夸克普画#01', 'vod_play_url': '1$a#2$b$$$2$b#1$a'}
        session = Mock()
        session.call.return_value = True, json.dumps({'url': 'https://example.test/clip',
            'header': {'Referer': 'https://example.test/'}, 'tvbox_resolver': 'same_file_preview',
            'tvbox_original_error': 'UnsatisfiedLinkError'})
        progress = Mock()
        result = resolve_dll_playback(Probe(session, None, 2, [], private=True),
                                      (row, lambda eps: eps[1]), progress, Mock(), 'flags')
        self.assertEqual(result, ('https://example.test/clip', {'Referer': 'https://example.test/'}))
        session.call.assert_called_once_with('playerContent', ['夸克原畫#01', 'b', 'flags'], 2)
        self.assertIn('普画', str(progress.call_args_list))

    def test_native_tool_does_not_substitute_media_or_preview_after_failure(self):
        row = {'vod_play_from': '夸克原画$$$夸克普画',
               'vod_play_url': '1$https://example.test/a.mp4$$$1$https://example.test/a.mp4'}
        for reply in [(False, '未捕获 Java 异常：Ljava/lang/UnsatisfiedLinkError;: PRIVATE'),
                      (False, 'playerContent 返回空'), (True, json.dumps({'url': '', 'parse': 0, 'jx': 0})),
                      (True, json.dumps({'url': 'https://example.test/watch', 'parse': 1})),
                      (True, json.dumps({'msg': '请登录 PRIVATE'}))]:
            session = Mock()
            session.call.return_value = reply
            with self.assertRaises((ValueError, RuntimeError)) as failure:
                resolve_dll_playback(Probe(session, None, 2, [], private=True),
                                     (row, lambda eps: eps[0]), Mock(), Mock(), '')
            self.assertNotIn('PRIVATE', str(failure.exception))
            session.call.assert_called_once()

    def test_dll_playback_keeps_original_loopback_address(self):
        probe = Mock()
        url = 'http://127.0.0.1:8096/kaiser?url=https%3A%2F%2Fexample.test%2Fclip.mp4'
        probe.call.side_effect = [({'状态': 'JSON'}, {'list': [{'vod_play_url': '1$a'}]}),
                                  ({'状态': 'JSON'}, {'url': url})]
        source = resolve_dll_playback(probe, ({'vod_id': 'item'}, lambda eps: eps[0]), Mock(), Mock(), '')
        self.assertEqual(source, (url, {}))
        self.assertEqual([c.args[0] for c in probe.call.call_args_list], ['detailContent', 'playerContent'])

    def test_dll_preview_option_is_interactive_only(self):
        for interactive, raw, flag, expected in [(True, False, '', '1'), (True, True, '', None),
                                                 (True, False, 'explicit', None), (False, False, '', None)]:
            probe = Mock()
            probe.call.return_value = ({'状态': '通过'}, None)
            args = SimpleNamespace(native_only=True, raw_spider=raw, cache_dir=None, timeout=2,
                                   allow_quality_fallback=True, flag=flag)
            warm_native(probe, args, Path('.'), {}, {}, '', [], Mock() if interactive else None, None, Mock())
            self.assertEqual(probe.call.call_args.args[1][-1].get('same_file_preview'), expected)

    def test_native_playback_cancellation_stops_before_player_call(self):
        probe = Mock()
        row = {'vod_play_from': 'UC原画', 'vod_play_url': '1$a'}
        with self.assertRaises(AnalysisCancelled):
            resolve_dll_playback(probe, (row, lambda eps: eps[0]), Mock(), Mock(side_effect=AnalysisCancelled), '')
        probe.call.assert_not_called()

    def test_private_playback_preserves_only_vetted_failure_details(self):
        reason = 'Spider 返回空结果，期间收到 HTTP 403'
        session = Mock()
        session.call.return_value = False, reason
        probe = Probe(session, None, 2, [], private=True)
        self.assertEqual(probe.call('detailContent', [])[0]['原因'], reason)
        session.call.return_value = False, reason + ' fixture-secret'
        self.assertNotIn('fixture-secret', probe.call('detailContent', [])[0]['原因'])
        timeout = ('playerContent 返回空（本次调用传输上下文：请求失败：12002(ERROR_WINHTTP_TIMEOUT) '
                   'phase=connect url=https://fixture-secret.invalid/path?key=fixture-secret）')
        session.call.return_value = False, timeout
        self.assertEqual(probe.call('playerContent', [])[0]['原因'],
                         'playerContent 返回空（本次调用发生 WinHTTP 超时 12002，phase=connect）')
        session.call.return_value = False, timeout.replace('playerContent 返回空', 'Spider 返回空结果，期间收到 HTTP 401')
        self.assertEqual(probe.call('playerContent', [])[0]['原因'],
                         'Spider 返回空结果，期间收到 HTTP 401（本次调用发生 WinHTTP 超时 12002，phase=connect）')
        session.call.return_value = False, '未捕获 Java 异常：Ljava/lang/NullPointerException;: fixture-secret'
        self.assertEqual(probe.call('playerContent', [])[0]['原因'],
                         'playerContent 发生 NullPointerException（已隐藏异常详情）')
        session.call.return_value = False, '未捕获 Java 异常：Lorg/json/JSONException;: fixture-secret'
        self.assertEqual(probe.call('playerContent', [])[0]['原因'],
                         'playerContent 发生 JSONException（已隐藏异常详情）')
        for malformed in ('未捕获 Java 异常：Ljava/lang/fixture-secret;', timeout + 'fixture-secret', timeout.replace('connect', 'fixture-secret'),
                          timeout.replace('12002', '99999'), 'fixture-secret' + timeout):
            session.call.return_value = False, malformed
            self.assertEqual(probe.call('playerContent', [])[0]['原因'], 'playerContent 失败（已隐藏账号会话详情）')
        session.call.side_effect = TimeoutError('fixture-secret')
        self.assertEqual(probe.call('playerContent', [])[0]['原因'], 'playerContent 超过 2 秒')

        def failure(_channel, _args, _folder, _report, progress, *_rest, **_options):
            progress('phase', '读取播放线路')
            raise RuntimeError(reason)

        with tempfile.TemporaryDirectory() as temp, patch('analyze_source.analyze', side_effect=failure):
            path = Path(temp) / 'latest-playback.json'
            with self.assertRaisesRegex(RuntimeError, '403'):
                run_playback(None, argparse.Namespace(native_only=False), None, {}, Mock(), Mock(), Mock(),
                             diagnostic_path=path)
            log = json.loads(path.read_text(encoding='utf-8'))
            self.assertEqual((log['phase'], log['outcome'], log['upstream_http_status']), ('detail', 'failed', 403))

    def test_spider_init_config_requires_approval_and_is_revoked(self):
        config = {'sites': [{'ext': '{"Cloud-drive":"original","other":1}'}]}
        sent = []

        def warm(method, values):
            self.assertEqual(method, '__warm__')
            ext = json.loads(values[0]['sites'][0]['ext'])
            self.assertEqual(ext['other'], 1)
            url = ext['Cloud-drive']
            if url != 'original':
                self.assertNotIn('test-session', str(values[0]))
                with urlopen(url, timeout=3) as response:
                    self.assertEqual(json.load(response), {'quarkCookie': '__puus=test-session'})
                    self.assertEqual(response.headers['Cache-Control'], 'no-store')
                with self.assertRaises(HTTPError):
                    urlopen(Request(url, headers={'Sec-Fetch-Mode': 'navigate'}), timeout=3)
                sent.append(url)
            return {'状态': '通过'}, None

        probe = SimpleNamespace(call=warm)
        args = SimpleNamespace(timeout=2, cache_dir=Path('.'))
        report = {'载体': {'SHA256': 'fixture-hash'}}
        relay = PlaybackRelay()
        try:
            ext = config['sites'][0]['ext']
            cookies = [{**FIXTURE_COOKIE, 'path': '/'}, {**FIXTURE_COOKIE, 'name': 'analytics', 'path': '/'}]
            warm_native(probe, args, Path('.'), report, config, ext, cookies, relay, Mock(return_value=False), Mock())
            self.assertFalse(sent)
            self.assertIn('未授权', report['频道网盘配置'])
            approve = Mock(return_value=True)
            warm_native(probe, args, Path('.'), report, config, ext, cookies, relay, approve, Mock())
            approve.assert_called_once_with('fixture-hash', ('quarkCookie',))
            self.assertEqual(len(sent), 1)
            self.assertIn('频道已读取', report['频道网盘配置'])
            with self.assertRaises(HTTPError) as denied:
                urlopen(sent[0], timeout=3)
            self.assertEqual(denied.exception.code, 404)
        finally:
            relay.close()

    def test_spider_init_preserves_configured_url_and_identifies_missing_cache(self):
        probe, approve = Mock(), Mock()
        relay = PlaybackRelay()
        args = SimpleNamespace(timeout=2, cache_dir=Path('.'))
        report = {'载体': {'SHA256': 'fixture-hash'}}
        try:
            for value, cookies, status in (
                ('https://example.test/cloud.json', [{**FIXTURE_COOKIE, 'path': '/'}], '保留了'),
                ('original', [], '未加载'),
                ('original', [FIXTURE_COOKIE], '未加载'),  # Path does not match the provider API.
            ):
                with self.subTest(value=value, cookies=bool(cookies)):
                    ext = json.dumps({'Cloud-drive': value})
                    config = {'sites': [{'ext': ext}]}
                    warm_native(probe, args, Path('.'), report, config, ext, cookies, relay, approve, Mock())
                    self.assertIs(probe.call.call_args.args[1][0], config)
                    self.assertIn(status, report['频道网盘配置'])
            approve.assert_not_called()
        finally:
            relay.close()

    def test_spider_init_unread_config_revoked_on_timeout_and_cancel(self):
        ext = '{"Cloud-drive":"original"}'
        config = {'sites': [{'ext': ext}]}
        args = SimpleNamespace(timeout=2, cache_dir=Path('.'))
        report = {'载体': {'SHA256': 'fixture-hash'}}
        cookies = [{**FIXTURE_COOKIE, 'path': '/'}]
        relay = PlaybackRelay()
        try:
            approve = Mock(return_value=True)
            session = Mock()
            session.call.side_effect = TimeoutError
            probe = Probe(session, None, 2, [], private=True)
            stage, _ = warm_native(probe, args, Path('.'), report, config, ext, cookies, relay, approve, Mock())
            self.assertEqual(stage['状态'], '失败')
            self.assertIn('未读取', report['频道网盘配置'])
            self.assertFalse(relay.init_configs)

            probe = Mock()
            with self.assertRaises(AnalysisCancelled):
                warm_native(probe, args, Path('.'), report, config, ext, cookies, relay, approve,
                            Mock(side_effect=(None, AnalysisCancelled())))
            probe.call.assert_not_called()
            self.assertFalse(relay.init_configs)
        finally:
            relay.close()

    def test_samples_preserve_declared_ids_and_line_filter(self):
        url = 'https://example.test/movie.mp4?x=$1#t=10'
        document = {'list': [
            {'vod_play_from': ' A $$$B', 'vod_play_url': '01$' + url + '#02$second$$$plain-id'},
            {'vod_play_from': 'C', 'vod_play_url': url},
            {'vod_play_from': 'D', 'vod_id': url},
            {'vod_play_url': '01$no-line'},
            {'vod_play_from': '  ', 'vod_play_url': '01$blank-line'},
        ]}
        self.assertEqual(list(episodes(document, None)), [('A', url), ('A', 'second'), ('B', 'plain-id'), ('C', url)])
        self.assertEqual(list(episodes(document, 'B')), [('B', 'plain-id')])
        self.assertEqual(list(episodes(document, 'D')), [])
        self.assertEqual(episode_list([document['list'][2]])[0].id, url)

    def test_select_search_item_episode(self):
        calls = []

        def reply(path, _headers):
            params = parse_qs(urlsplit(path).query)
            calls.append(params)
            if params.get('ac') == ['detail']:
                document = {'list': [{'vod_play_from': 'a$$$b', 'vod_play_url': '01$id1#02$id2$$$03$id3'}]}
            else:
                document = {'url': 'https://example.test/clip.mp4', 'header': '{"Referer":"https://example.test/"}'}
            return 200, {'Content-Type': 'application/json'}, json.dumps(document).encode()

        with http_fixture(reply) as url:
            probe = Probe(HttpType4(url, {}), None, 2, [])
            result = resolve_reference_playback(probe, '', ({'vod_id': 'selected'}, lambda episodes: episodes[1]),
                                      lambda *_: None, lambda: None)
        self.assertEqual(calls[0]['ids'], ['selected'])
        self.assertEqual(calls[1]['play'], ['id2'])
        self.assertEqual(calls[1]['flag'], ['a'])
        self.assertEqual(result, ('https://example.test/clip.mp4', {'Referer': 'https://example.test/'}))
        self.assertEqual(episode_list([{'vod_play_url': 'https://example.test/video?x=$1#t=10'}])[0].id,
                         'https://example.test/video?x=$1#t=10')

    def test_quark_episode_uses_the_same_transfer_for_home_and_search(self):
        file = {'sId': 'share', 'pdir_fid': '0', 'fid': 'original', 'file_name': 'episode.mp4'}
        detail = {'vod_play_from': '夸父智', 'vod_play_url': '01$' + json.dumps(file)}
        numbered = {**detail, 'vod_play_from': '夸父智1'}
        for item, expected in ((detail, []), (numbered, []), ({'vod_id': 'search-item'}, ['search-item'])):
            with self.subTest(item=item):
                probe = Mock()
                probe.call.return_value = {'状态': 'JSON'}, {'list': [detail]}
                transfer = Mock(return_value=('https://example.test/preview.m3u8', {}))
                result = resolve_reference_playback(probe, '', (item, lambda entries: entries[0]), Mock(), Mock(),
                                          transfers=((quark_episode, transfer),))
                transfer.assert_called_once_with(file)
                self.assertEqual(result, transfer.return_value)
                if expected:
                    probe.call.assert_called_once_with('detailContent', ['', *expected])
                else:
                    probe.call.assert_not_called()
        for line, flag in (('夸父智', '优汐'), ('夸父代理', None), ('阿狸原', 'quark')):
            bad = {**detail, 'vod_play_from': line, 'vod_play_url': '01$' + json.dumps({**file, 'flag': flag})}
            self.assertIsNone(quark_episode(episode_list([bad])[0]))

    def test_uc_numbered_share_uses_saved_cookie_and_host_playback(self):
        item = {'sId': 'share', 'pdir_fid': 'folder', 'fid': 'file', 'file_name': 'clip.mp4'}
        detail = {'vod_play_from': '优汐无限1', 'vod_play_url': '01$' + json.dumps(item)}
        calls = []
        url = 'https://media.uc.cn/clip.mp4'

        def api(request, *, timeout):
            path = urlsplit(request.full_url).path
            calls.append(path.rsplit('/', 1)[-1])
            if path.endswith('/token'):
                self.assertIsNone(request.get_header('Cookie'))
                data = {'stoken': 'fixture-share-token'}
            elif path.endswith('/detail'):
                self.assertEqual(parse_qs(urlsplit(request.full_url).query)['pdir_fid'], ['folder'])
                self.assertEqual(request.get_header('Cookie'), '__puus=test-session')
                data = {'list': [{**item, 'dir': False, 'share_fid_token': 'fixture-file-token'}]}
            else:
                self.assertTrue(path.endswith('/download'))
                self.assertEqual(request.get_header('Cookie'), '__puus=test-session')
                self.assertEqual(json.loads(request.data)['fid_token_list'], ['fixture-file-token'])
                data = [{'download_url': url}]
            return io.BytesIO(json.dumps({'code': 0, 'data': data}).encode())

        def media(request, *, timeout):
            self.assertEqual(request.full_url, url)
            self.assertEqual(request.get_header('Cookie'), '__puus=test-session')
            self.assertEqual(request.get_header('Range'), 'bytes=0-511')
            return io.BytesIO(b'\x00\x00\x00\x18ftypmp42')

        with tempfile.TemporaryDirectory() as directory, patch('source_uc_playback.CloudCache') as cache:
            cache.return_value.load.return_value = [{**FIXTURE_COOKIE, 'domain': '.uc.cn', 'path': '/'}]
            adapter = UcPlayback(directory, Mock(), Mock())
            cache.return_value.load.assert_called_once_with('uc')
            adapter.api.open = api
            adapter.media.open = media
            probe = Mock()
            self.assertEqual(resolve_reference_playback(probe, '', (detail, lambda options: options[0]), Mock(), Mock(),
                                              transfers=((uc_episode, adapter.play),))[0], url)
            probe.call.assert_not_called()
            self.assertEqual(calls, ['token', 'detail', 'download'])

        conflict = {**detail, 'vod_play_url': '01$' + json.dumps({**item, 'flag': '夸父原'})}
        self.assertIsNone(uc_episode(episode_list([conflict])[0]))

    def test_quark_transfer_will_not_clean_unregistered_folder_or_subfolders(self):
        with tempfile.TemporaryDirectory() as directory:
            client = QuarkTransfer(directory, Mock(), Mock())
            client.request = Mock()
            with patch.object(client, 'list_files', return_value=[{
                    'file_name': FOLDER, 'fid': 'foreign', 'pdir_fid': '0', 'dir': True}]):
                with self.assertRaisesRegex(TransferError, '未清理'):
                    client.workspace()
            with patch.object(client, 'list_files', return_value=[]):
                with self.assertRaisesRegex(TransferError, '未清理'):
                    client.workspace(create=False)
            with patch.object(client, 'children', return_value=[{'fid': 'nested', 'pdir_fid': 'own', 'dir': True}]):
                with self.assertRaisesRegex(TransferError, '未清理'):
                    client.clean('own')
            client.request.assert_not_called()

    def test_quark_download_session_cookie_scope_and_rotation(self):
        request = Request('https://drive-pc.quark.cn/1/clouddrive/file/download')
        cdn = 'https://dl-test.drive.quark.cn/movie'
        with tempfile.TemporaryDirectory() as directory:
            client = QuarkTransfer(directory, Mock(), Mock())
            client.rows = [dict(FIXTURE_COOKIE, domain='drive-pc.quark.cn', path='/')]
            for token in ('first', 'second'):
                headers = Message()
                headers.add_header('Set-Cookie', f'__puus={token}; Domain=.quark.cn; Path=/; Secure')
                headers.add_header('Set-Cookie', '__puus=foreign; Domain=.example.test; Path=/')
                response = Mock()
                response.info.return_value = headers
                client.apply_session_update(response, request)
                self.assertEqual(playback_cookie_header(client.rows, cdn), '__puus=' + token)
                self.assertFalse(playback_cookie_header(client.rows, 'https://example.test/movie'))
            self.assertEqual(len(client.rows), 2)

    def test_quark_original_accepts_only_the_exact_copy_and_scoped_download_host(self):
        url = 'https://dl-test.drive.quark.cn/download'
        row = {'fid': 'copy', 'pdir_fid': 'managed', 'size': 4096, 'dir': False}
        record = {**row, 'download_url': url}
        with tempfile.TemporaryDirectory() as directory:
            client = QuarkTransfer(directory, Mock(), Mock())
            client.rows = [{**FIXTURE_COOKIE, 'path': '/'}]
            client.request = Mock(return_value=[record])
            source = client.original(row)
            client.request.assert_called_once_with('file/download', '获取原文件地址',
                                                   data={'fids': ['copy']}, original=True)
            self.assertIsInstance(source, QuarkOriginalSource)
            self.assertEqual((source[0], source.size), (url, 4096))
            for change in ({'size': 2048}, {'fid': 'else'}, {'pdir_fid': 'else'},
                           {'download_url': 'https://dl-test.drive.quark.cn.example.test/file'},
                           {'download_url': 'http://dl-test.drive.quark.cn/file'}):
                client.request.return_value = [{**record, **change}]
                with self.assertRaises(TransferError):
                    client.original(row)

    def test_quark_transfer_uses_original_after_confirming_the_copy(self):
        item = {'sId': 'share', 'pdir_fid': 'parent', 'fid': 'source', 'file_name': 'sample.mp4'}
        shared = {'fid': 'source', 'file_name': 'sample.mp4', 'dir': False, 'size': 4096,
                  'share_fid_token': 'fixture'}
        copy = {**shared, 'fid': 'copy', 'pdir_fid': 'managed'}
        with tempfile.TemporaryDirectory() as directory:
            client = QuarkTransfer(directory, Mock(), Mock())
            client.request = Mock(side_effect=[{}, {'stoken': 'fixture'}, {'task_id': 'task'}])
            client.list_files = Mock(return_value=[shared])
            client.workspace = Mock(return_value='managed')
            client.clean = Mock()
            client.wait_task = Mock(return_value={'save_as': {'save_as_top_fids': ['copy']}})
            client.children = Mock(return_value=[copy])
            client.original = Mock()
            client.preview = Mock()
            self.assertIs(client.transfer(item), client.original.return_value)
            client.clean.assert_called_once_with('managed')
            client.original.assert_called_once_with(copy)
            client.preview.assert_not_called()

    def test_quark_original_http_failure_diagnostic(self):
        source = QuarkOriginalSource('https://dl-test.drive.quark.cn/movie?signature=fixture-secret', {}, 4096)
        with tempfile.TemporaryDirectory() as tmp, patch('analyze_source.analyze', return_value=source), \
                patch('analyze_source.quark_original_handoff', side_effect=TransferError('夸克原文件 Range 请求返回 HTTP 412。')):
            path = Path(tmp) / 'log.json'
            with self.assertRaises(TransferError):
                run_playback(None, argparse.Namespace(native_only=False), None, {}, Mock(), Mock(), Mock(), diagnostic_path=path)
            text = path.read_text(encoding='utf-8')
            self.assertEqual(json.loads(text)['range_http_status'], 412)
            self.assertNotIn('fixture-secret', text)

    def test_quark_handoff_rejects_preview_range_and_untrusted_redirect(self):
        data = b'\x1aE\xdf\xa3' + bytes(1020)
        url = 'https://dl-test.drive.quark.cn/download'
        source = QuarkOriginalSource(url, {'Cookie': 'fixture=1'}, 4096)
        relay = PlaybackRelay()
        calls = []

        def upstream(target, headers, range_header, head, scope):
            self.assertEqual((target, headers, head), (url, {'Cookie': 'fixture=1'}, False))
            self.assertTrue(scope(target))
            self.assertFalse(scope('https://example.test/file'))
            calls.append(range_header)
            if mode == 'redirect':
                return 302, {'location': 'https://example.test/file'}, io.BytesIO(), target
            total = 4096 if mode == 'original' else 2048
            return 206, {'content-range': f'{range_header.replace("=", " ")}/{total}',
                         'content-type': 'video/x-matroska', 'content-length': '1024'}, io.BytesIO(data), target

        try:
            with patch.object(relay, 'remote_response', side_effect=upstream):
                mode = 'original'
                self.assertTrue(quark_original_handoff(relay, source, Mock()).startswith('http://127.0.0.1:'))
                self.assertEqual(calls, ['bytes=0-1023', 'bytes=2048-3071'])
                for mode in ('preview', 'redirect'):
                    with self.assertRaises(TransferError):
                        quark_original_handoff(relay, source, Mock())
        finally:
            relay.close()

    def test_quark_preview_selects_only_accessible_ready_renditions(self):
        def entry(quality, access, url, success=True):
            return {'resolution': quality, 'accessable': access, 'video_info': {'url': url, 'success': success}}

        url = 'https://example.test/preview.m3u8'
        denied = entry('4k', False, 'https://example.test/not-authorized.m3u8')
        lower = entry('high', True, url)
        invalid = entry('2k', True, 'http://example.test/no-tls.m3u8')
        unready = entry('super', True, 'https://example.test/processing.m3u8', success=False)
        self.assertEqual(preview_url({'default_resolution': '4k', 'video_list': [denied, invalid, unready, lower]}), url)
        with self.assertRaises(TransferError):
            preview_url({'default_resolution': '4k', 'video_list': [denied, invalid, unready]})

    def test_hls_range_and_cross_origin_redirect(self):
        received = []

        def other(path, headers):
            received.append(tuple(headers.get(name) for name in ('Cookie', 'Authorization', 'Referer', 'User-Agent', 'Range')))
            if path == '/cross.m3u8' and headers.get('Referer'):
                return 200, {'Content-Type': 'application/vnd.apple.mpegurl'}, b'#EXTM3U\nchunk.ts\n'
            if headers.get('Referer') and headers.get('Range') == 'bytes=1-2':
                return 206, {'Content-Range': 'bytes 1-2/3'}, b'23'
            return 200, {}, b'ok'

        with http_fixture(other) as cross:
            def upstream(path, headers):
                if path == '/playlist.m3u8':
                    if headers.get('Range'):
                        return 416, {}, b''
                    return 200, {'Content-Type': 'application/vnd.apple.mpegurl'}, b'#EXTM3U\nchunk.ts\n'
                if path == '/extensionless':
                    content_type = {'Content-Type': 'application/vnd.apple.mpegurl'}
                    if headers.get('Range'):
                        return 206, {**content_type, 'Content-Range': 'bytes 0-6/17'}, b'#EXTM3U'
                    return 200, content_type, b'#EXTM3U\nchunk.ts\n'
                if path == '/octet-manifest':
                    content_type = {'Content-Type': 'application/octet-stream'}
                    if headers.get('Range'):
                        return 206, {**content_type, 'Content-Range': 'bytes 0-9/20'}, b'\xef\xbb\xbf#EXTM3U'
                    return 200, content_type, b'\xef\xbb\xbf#EXTM3U\nchunk.ts\n'
                if path == '/redirect':
                    return 302, {'Location': cross + '/done'}, b''
                if path == '/cross.m3u8':
                    return 302, {'Location': cross + '/cross.m3u8'}, b''
                if headers.get('Cookie') != 'fixture=1' or headers.get('Range') != 'bytes=1-2':
                    return 400, {}, b''
                return 206, {'Content-Range': 'bytes 1-2/3'}, b'23'

            with http_fixture(upstream) as root:
                relay = PlaybackRelay()
                try:
                    headers = {'Cookie': 'fixture=1', 'Referer': root}
                    for path in ('/playlist.m3u8', '/extensionless', '/octet-manifest'):
                        playlist = relay.register(root + path, headers)
                        request = Request(playlist, headers={'Range': 'bytes=0-'})
                        with urlopen(request, timeout=3) as response:
                            self.assertEqual(response.status, 200)
                            segment = response.read().decode().splitlines()[1]
                        self.assertTrue(segment.startswith(f'http://127.0.0.1:{relay.port}/stream/'))
                        with urlopen(Request(segment, headers={'Range': 'bytes=1-2'}), timeout=3) as response:
                            self.assertEqual((response.status, response.read()), (206, b'23'))
                    redirect = relay.register(root + '/redirect', {**headers, 'Authorization': 'Bearer fixture',
                                                                    'User-Agent': 'TVBoxFixture'})
                    with urlopen(Request(redirect, headers={'Range': 'bytes=1-2'}), timeout=3) as response:
                        self.assertEqual((response.status, response.read()), (206, b'23'))
                    private = relay.register(root + '/redirect', {**headers, 'Referer': root + '/page?token=fixture',
                                                                   'User-Agent': 'TVBoxFixture'})
                    with urlopen(private, timeout=3) as response:
                        self.assertEqual(response.read(), b'ok')
                    self.assertEqual(received, [(None, None, root, 'TVBoxFixture', 'bytes=1-2'),
                                                (None, None, None, 'TVBoxFixture', None)])
                    hls = relay.register(root + '/cross.m3u8', {**headers, 'Authorization': 'Bearer fixture',
                                                                     'User-Agent': 'TVBoxFixture'})
                    with urlopen(hls, timeout=3) as response:
                        segment = response.read().decode().splitlines()[1]
                    with urlopen(Request(segment, headers={'Range': 'bytes=1-2'}), timeout=3) as response:
                        self.assertEqual((response.status, response.read()), (206, b'23'))
                    self.assertEqual(received[-2:], [(None, None, root, 'TVBoxFixture', None),
                                                     (None, None, root, 'TVBoxFixture', 'bytes=1-2')])
                    with self.assertRaises(HTTPError) as denied:
                        urlopen(Request(playlist, headers={'Origin': 'http://example.test'}), timeout=3)
                    self.assertEqual(denied.exception.code, 403)
                finally:
                    relay.close()

    def test_launch_command(self):
        path = Path('C:/Program Files/DAUM/PotPlayer/PotPlayerMini64.exe')
        url = 'https://example.test/media.mp4?a=1&b=2'
        with patch('source_playback.subprocess.Popen') as popen:
            launch_potplayer(path, url)
        popen.assert_called_once_with([str(path), url], cwd=path.parent)

    @unittest.skipUnless(os.environ.get('TVBOX_TEST_POTPLAYER'), 'opt-in: opens PotPlayer')
    def test_installed_potplayer_requests_media(self):
        sound = io.BytesIO()
        with wave.open(sound, 'wb') as audio:
            audio.setparams((1, 2, 8000, 0, 'NONE', 'not compressed'))
            audio.writeframes(b'\x00\x00' * 16000)
        requested = threading.Event()

        def reply(path, headers):
            if path == '/fixture.wav' and headers.get('X-Analyzer-Fixture') == 'true':
                requested.set()
                return 200, {'Content-Type': 'audio/wav'}, sound.getvalue()
            return 404, {}, b''

        with http_fixture(reply) as upstream, tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / 'snapshot.xml'
            source.write_text('<rss/>', encoding='utf-8')
            channel = Channel(('fixture',), str(source), {'key': 'fixture', 'type': 0, 'api': str(source)}, '',
                              direct_kind='CMS')
            args = argparse.Namespace(native_only=True, reuse_cloud_cookies=False)
            item = {'vod_url': upstream + '/fixture.wav', 'header': {'X-Analyzer-Fixture': 'true'}}
            processes = []

            def record_launch(executable, url):
                processes.append(launch_potplayer(executable, url))

            relay = None
            try:
                with patch('analyze_source.launch_potplayer', side_effect=record_launch):
                    relay = run_playback(channel, args, locate_potplayer(), item, lambda episodes: episodes[0], Mock(), Mock())
                self.assertIsNotNone(relay)
                self.assertTrue(requested.wait(16), 'PotPlayer did not request the local media fixture')
            finally:
                for process in processes:
                    if process.poll() is None:
                        process.terminate()
                        process.wait(timeout=5)
                if relay:
                    relay.close()

    def test_cookie_filter_and_session_detection(self):
        accepted = provider_cookies('quark', [FIXTURE_COOKIE, {**FIXTURE_COOKIE, 'domain': 'quark.cn.example.test'},
                                               {**FIXTURE_COOKIE, 'expires': 1}])
        self.assertEqual(accepted, [FIXTURE_COOKIE])
        self.assertTrue(browser_session_changed('quark', [], accepted))
        self.assertFalse(browser_session_changed('quark', accepted, accepted))
        self.assertFalse(browser_session_changed('quark', [], [{**FIXTURE_COOKIE, 'name': 'analytics'}]))
        match = 'https://pan.quark.cn/api/item'
        self.assertEqual(playback_cookie_header(accepted, match), '__puus=test-session')
        self.assertEqual(playback_cookie_header(accepted, match, '__puus=explicit'), '')
        for url in ('http://pan.quark.cn/api/item', 'https://pan.quark.cn:444/api/item',
                    'https://pan.quark.cn.example.test/api/item', 'https://pan.quark.cn/apix'):
            self.assertEqual(playback_cookie_header(accepted, url), '')

    def test_cloud_auth_requires_provider_specific_success(self):
        fixtures = {
            'quark': ({'status': 200, 'code': 0, 'data': {'list': []}}, {'status': 401, 'code': 31001}),
            'uc': ({'status': 200, 'code': 0, 'data': {'list': []}}, {'status': 401, 'code': 31001}),
            'baidu': ({'errno': 0, 'list': []}, {'errno': -6}),
            '115': ({'state': 0, 'data': {'user_id': 'fixture'}}, {'state': 1, 'data': {'gray_theme': 0}}),
        }
        for key, (valid, guest) in fixtures.items():
            with self.subTest(key=key):
                self.assertTrue(authenticated_reply(key, valid))
                self.assertFalse(authenticated_reply(key, guest))
                self.assertFalse(authenticated_reply(key, {'success': True}))

    def test_cloud_scan_saves_only_after_cookie_reuse_and_handles_refresh(self):
        cache, verify, capture, qr = Mock(), Mock(side_effect=[False, True]), Mock(side_effect=[b'1', b'2']), Mock()
        refresh, stop = threading.Event(), threading.Event()
        refresh.set()
        guest = {**FIXTURE_COOKIE, 'name': 'analytics'}
        context = Mock()
        context.cookies.side_effect = [[guest], [FIXTURE_COOKIE]]
        self.assertTrue(wait_for_cloud_save('quark', cache, context, Mock(), verify, refresh, stop,
                                            Mock(), qr, capture=capture))
        self.assertEqual([call.args for call in qr.call_args_list], [(b'1',), (b'2',)])
        self.assertEqual([call.args[1] for call in verify.call_args_list], [[guest], [FIXTURE_COOKIE]])
        cache.save.assert_called_once_with('quark', [FIXTURE_COOKIE])

    def test_cloud_scan_cancel_after_verify_does_not_save(self):
        cache, stop = Mock(), threading.Event()

        def verify(*_):
            stop.set()
            return True

        self.assertFalse(wait_for_cloud_save('quark', cache, SimpleNamespace(cookies=lambda: [FIXTURE_COOKIE]),
                                             Mock(), verify, threading.Event(), stop, Mock(), Mock(),
                                             capture=Mock(return_value=b'qr')))
        cache.save.assert_not_called()

    def test_cloud_submit_rechecks_unchanged_cookie_without_waiting(self):
        cache, verify, pending = Mock(), Mock(side_effect=[False, False, True]), Mock()
        page, submit = Mock(), threading.Event()
        ticks = iter((False, True, True))

        def wait(_):
            if next(ticks):
                submit.set()

        page.wait_for_timeout.side_effect = wait
        context = SimpleNamespace(cookies=lambda: [FIXTURE_COOKIE])
        self.assertTrue(wait_for_cloud_save('quark', cache, context, page, verify, threading.Event(),
                                            threading.Event(), Mock(), Mock(), submit=submit,
                                            submission_pending=pending, capture=Mock(return_value=b'qr'),
                                            poll_interval=60))
        self.assertEqual(verify.call_count, 3)
        pending.assert_called_once()
        cache.save.assert_called_once_with('quark', [FIXTURE_COOKIE])

    def test_cloud_queue_skips_verified_and_waits_for_each_save(self):
        cache = Mock()
        cache.load.side_effect = lambda key: [FIXTURE_COOKIE] if key == 'quark' else []
        events = []

        def scan(key):
            events.append(('scan', key))
            return key != '115'

        result = process_cloud_queue(('夸父', 'Quark', '优汐', '嘟嘟', '115', '阿狸'), cache, threading.Event(),
                                     lambda phase, key, _: events.append((phase, key)), Mock(return_value=True),
                                     scan, check_existing=True)
        self.assertFalse(result)
        self.assertEqual(events, [('hint', 'quark'), ('verified', 'quark'),
                                  ('opening', 'uc'), ('scan', 'uc'), ('saved', 'uc'),
                                  ('opening', 'baidu'), ('scan', 'baidu'), ('saved', 'baidu'),
                                  ('opening', '115'), ('scan', '115')])

    def test_cloud_preview_without_share_number_requires_exact_pair(self):
        for provider in ('夸克', '摆渡', 'UC'):
            first = (provider + '原畫', 'a')
            preview = (provider + '普画', 'a')
            row = {'vod_play_from': first[0] + '$$$' + preview[0], 'vod_play_url': '1$a$$$1$a'}
            self.assertEqual(cloud_preview_sample({'list': [row]}, first), preview)
            self.assertIsNone(cloud_preview_sample({'list': [row, row]}, first))
            numbered = dict(row, vod_play_from=row['vod_play_from'] + '#01')
            self.assertIsNone(cloud_preview_sample({'list': [numbered]}, first))
            changed = dict(row, vod_play_url='1$a$$$1$b')
            self.assertIsNone(cloud_preview_sample({'list': [changed]}, first))

    def test_cloud_samples_prioritize_reordered_preview_without_crossing_rows(self):
        row = {'vod_play_from': '夸克原畫#01$$$夸克原畫#02$$$夸克原畫#03$$$夸克普畫#01',
               'vod_play_url': '1$a#2$b$$$1$c$$$1$d$$$2$b#1$a'}
        first = ('夸克原畫#01', 'a')
        self.assertEqual(list(cloud_line_samples({'list': [row]}, first)),
                         [first, ('夸克普畫#01', 'a'), ('夸克原畫#02', 'c')])
        self.assertIsNone(cloud_preview_sample({'list': [row, row]}, first))
        row['vod_play_url'] = row['vod_play_url'].replace('2$b#1$a', '2$b#3$a')
        self.assertIsNone(cloud_preview_sample({'list': [row]}, first))

    def test_numeric_zero_folder_and_child_are_valid_ids(self):
        probe = Mock()
        probe.call.side_effect = [({'状态': 'JSON'}, {'list': [{'vod_id': 0, 'vod_tag': 1},
                                                             {'vod_id': 'file', 'vod_name': 'test'}]}),
                                  ({'状态': 'JSON'}, {'list': [{'vod_play_from': 'x', 'vod_play_url': 'test$id'}]}),
                                  ({'状态': 'JSON'}, {'url': 'https://example.test/video.mp4'})]
        resolve_dll_playback(probe, ({'vod_tag': 'folder', 'vod_id': 0}, lambda rows: rows[0]), Mock(), Mock())
        self.assertEqual(probe.call.call_args_list[0].args, ('categoryContent', ['0', '1', 1, '{}']))
        self.assertEqual(probe.call.call_args_list[1].args, ('detailContent', ['file']))

    def test_cloud_samples_respect_row_provider_and_limit(self):
        item = {'vod_play_from': '夸克原畫#01$$$夸克普畫#01$$$摆渡原畫#02$$$夸克原畫#03$$$夸克普畫#03',
                'vod_play_url': '1$a#2$b$$$1$c#2$d$$$1$e$$$1$f$$$1$g'}
        doc = {'list': [item, {'vod_play_from': '夸克普畫#05', 'vod_play_url': '1$x'}]}
        first = ('夸克原畫#01', 'a')
        self.assertEqual(list(cloud_line_samples(doc, first)), [first, ('夸克普畫#01', 'c'), ('夸克原畫#03', 'f')])
        self.assertEqual(list(cloud_line_samples(doc, ('other', 'a'))), [('other', 'a')])

    def test_full_analysis_without_leaf_cannot_pass_as_search_only(self):
        channel = SimpleNamespace(direct_kind='JAR/DEX', kind='JAR/DEX')
        stage = {'方法': 'categoryContent', 'DLL': {'状态': 'JSON'}, '差分': '单侧或未执行'}
        report = {'阶段': [stage]}
        self.assertEqual(analysis_exit_code(report, channel, True), 0)
        report['未执行阶段'] = {'详情': '未取得详情 ID', '播放地址': '没有剧集'}
        self.assertEqual(analysis_exit_code(report, channel, True), 1)

    def test_loopback_and_negative_code_are_distinct_call_local_observations(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'native.log'
            event = '[http] loopback request port=8123 path_sha256=' + 'a' * 64 + ' configured=0'
            resp = ('[net_crypto] OkHttp GET endpoint=PRIVATE status=200 response_bytes=20 '
                    f'response_sha256={"0" * 64} response_shape=code:number '
                    'response_meta=code=-101,msg=PRIVATE elapsed_ms=2')
            path.write_text('\n'.join([event, event, event.replace('8123', '99999'), resp,
                                       resp.replace('-101', '-123456789012345')]), encoding='utf8')
            offset, evidence = read_evidence(path, 0)
            self.assertEqual(set(evidence), {'WinHTTP 回环请求 port=8123 configured=0',
                                             'OkHttp HTTP 200 JSON code=-101 bytes=20'})
            self.assertEqual(read_evidence(path, offset)[1], [])
            stage = {'方法': 'playerContent', '差分': '单侧或未执行', 'JVM': {}, 'DLL': {
                '原因': 'ERROR_WINHTTP_TIMEOUT phase=connect', '证据': evidence}}
            self.assertIn('8123', cause(stage))
            stage['DLL']['原因'] = 'ERROR_WINHTTP_TIMEOUT phase=headers'
            self.assertNotIn('8123', cause(stage))

    def test_player_timeout_only_attributes_exact_local_transport_target(self):
        session = Mock()
        probe = Probe(session, None, 1, [])
        for target, expected in [('127.0.0.1:8192', 8192), ('[::1]:1199', 1199), ('localhost:486', 486),
                                 ('localhost:0', None), ('localhost:65536', None), ('localhost.test:81', None),
                                 ('127.0.0.1:8192@PRIVATE.test', None), ('localhost:81/path?key=PRIVATE', None)]:
            session.call.return_value = False, (
                'playerContent 返回空（本次调用传输上下文：请求失败：12002(ERROR_WINHTTP_TIMEOUT) '
                f'phase=connect url=<target http://{target}>）')
            result, _ = probe.call('playerContent', [])
            self.assertEqual(result.get('回环连接超时端口'), expected)
            self.assertNotIn('PRIVATE', str(result))
            self.assertNotIn('<target', str(result))
            if expected:
                stage = {'方法': 'playerContent', '差分': '单侧或未执行', 'DLL': result, 'JVM': {}}
                self.assertIn(str(expected), cause(stage))

    def test_connect_timeout_evidence_keeps_phase_not_url(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'native.log'
            event = 'WinHTTP transport error=12002 phase=connect elapsed_ms=124.500'
            path.write_text(event + ' url=https://fixture-secret.invalid/', encoding='utf-8')
            self.assertEqual(read_evidence(path, 0)[1], [event])

    def test_line_cache_and_file_shape_are_independent(self):
        report = {'网盘 Cookie 缓存': {'DLL 已接收': True, '已读取': ['夸克网盘']}}
        uc = {'网盘 Cookie 缓存': {'DLL 已接收': True, '已读取': ['UC 网盘']}}
        self.assertTrue(cloud_line_input('UC原畫#01', 'opaque', uc)['DLL 已接收该网盘缓存'])
        self.assertFalse(cloud_line_input('UC原畫#01', 'opaque', report)['DLL 已接收该网盘缓存'])
        line = '夸克原畫#01'
        self.assertEqual(cloud_line_input(line, 'opaque', report),
                         {'网盘': '夸克网盘', 'DLL 已接收该网盘缓存': True, '符合网盘文件参数格式': False})
        file = {'sId': 'share', 'fid': 'file', 'pdir_fid': '0', 'file_name': 'example.mp4'}
        self.assertTrue(cloud_line_input(line, json.dumps(file), {})['符合网盘文件参数格式'])
        file['flag'] = '摆渡原畫#02'
        self.assertFalse(cloud_line_input(line, json.dumps(file), report)['符合网盘文件参数格式'])
        self.assertFalse(cloud_line_input('摆渡原畫#02', '0', report)['DLL 已接收该网盘缓存'])

    def test_failed_initializer_is_not_reported_as_a_missing_class(self):
        stage = {'方法': 'categoryContent', '差分': '单侧或未执行', 'JVM': {}, 'DLL': {
            '原因': 'NoClassDefFoundError: Could not initialize class LFixture;'}}
        self.assertIn('<clinit>', cause(stage))
        stage['DLL']['原因'] = 'NoClassDefFoundError: LMissing;'
        self.assertIn('类加载', cause(stage))

    def test_category_first_page_checks_real_ids_not_home_or_transport_alone(self):
        channel = SimpleNamespace(direct_kind='JAR/DEX', kind='JAR/DEX')
        for rows, page, expected in [([], '1', 1), ([{'vod_id': '  '}], '1', 1),
                                     ([{'vod_id': 0, 'vod_tag': 'folder'}], '1', 0), ([], '2', 0)]:
            session = Mock()
            doc = {'list': rows}
            session.call.return_value = ({'状态': 'JSON', '证据': ['WinHTTP status=404 bytes=138']}, doc)
            stages = []
            result = compare_stage('categoryContent', {'分类 ID 指纹': 'hash', '页': page}, session, None,
                                   [], [], '', stages, Mock())
            self.assertIs(result[0], doc)
            self.assertEqual(analysis_exit_code({'阶段': stages}, channel, True), expected)
            if expected:
                self.assertIn('404', stages[0]['DLL']['原因'])
                self.assertEqual(stages[0]['DLL']['返回状态'], 'JSON')

    def test_samples_prefer_shared_ids_and_never_replace_manual_selection(self):
        pages = [('category', {'list': [{'vod_id': 'a'}, {'vod_id': 'b'}, {'vod_id': 'b'}]}, None),
                 ('search', None, {'list': [{'vod_id': 'b'}, {'vod_id': 'c'}]})]
        self.assertEqual(detail_samples(pages), [('b', '两侧均返回', 'category'), ('a', 'DLL', 'category'),
                                                 ('c', 'JVM', 'search')])
        self.assertEqual(detail_samples(pages, 'fixed'), [('fixed', '手动指定', 'manual')])

    def test_detail_exit_checks_matching_episodes_not_only_metadata(self):
        channel = SimpleNamespace(direct_kind='JAR/DEX', kind='JAR/DEX')
        sessions = [Mock(), Mock()]
        for session in sessions:
            session.call.return_value = ({'状态': 'JSON', '结果': {'条目数': 1}},
                                         {'list': [{'vod_play_from': 'A', 'vod_play_url': 'name$id'}]})
        stages = []
        for flag, expected in [('B', 1), ('A', 0)]:
            compare_stage('detailContent', {}, *sessions, ['id'], ['id'], 'ext', stages, Mock(),
                          requested_flag=flag)
            self.assertEqual(analysis_exit_code({'阶段': stages}, channel, False), expected)
        self.assertEqual([s['DLL']['匹配剧集数'] for s in stages], [0, 1])
        self.assertEqual(sessions[1].call.call_args.args, ('detailContent', ['ext', 'id']))

    def test_exit_code_requires_a_nonempty_detail_after_retries(self):
        channel = SimpleNamespace(direct_kind='JAR/DEX', kind='JAR/DEX')
        def row(method, state, count=0):
            return {'方法': method, 'DLL': {'状态': state, '结果': {'条目数': count}}, '差分': '单侧或未执行'}
        stages = [row('homeVideoContent', '空字符串'), row('searchContent', 'JSON')]
        def code():
            return analysis_exit_code({'阶段': stages}, channel, True)
        self.assertEqual(code(), 0)
        stages.extend([row('detailContent', '空字符串')] * 3)
        self.assertEqual(code(), 1)
        stages[-1] = row('detailContent', 'JSON')
        self.assertEqual(code(), 1)
        stages[-1] = row('detailContent', 'JSON', 1)
        self.assertEqual(code(), 0)

    def test_cloud_aliases_recognize_known_flags_but_not_urls_or_unknown_labels(self):
        cases = {'夸父扫码登录': 'quark', ' 夸父原 ': 'quark', '优汐无限': 'uc', 'ＵＣ 网盘': 'uc',
                 '嘟嘟': 'baidu', '阿狸': 'aliyun', '阿狸原': 'aliyun', '阿狸智': 'aliyun',
                 '阿里云盘': 'aliyun', '夸父原2': 'quark', '优汐智１': 'uc', '夸父代理1': None,
                 '夸克原畫#01': 'quark', '夸克普画#02': 'quark', '摆渡原画#02': 'baidu', '摆渡普畫#02': 'baidu',
                 'UC原畫#01': 'uc', 'ＵＣ 普画＃０２': 'uc', 'uc普畫#00': None, 'UC原畫#01/': None,
                 '夸克原畫#00': None, '夸克原畫#001': None, '摆渡原畫#02/': None, '摆渡原畫#02夸克': None,
                 'https://pan.quark.cn': None, '伪夸父': None, '阿狸剧场': None}
        for label, key in cases.items():
            with self.subTest(label=label):
                self.assertEqual(cloud_provider(label), key)

    @unittest.skipUnless(os.name == 'nt', 'Windows DPAPI')
    def test_channel_scan_aliases_use_existing_provider_cache_and_keep_selection_index(self):
        with tempfile.TemporaryDirectory() as folder:
            cache = CloudCache(folder)
            rows = {'quark': FIXTURE_COOKIE,
                    'uc': {**FIXTURE_COOKIE, 'domain': '.uc.cn', 'value': 'uc-fixture'},
                    'baidu': {**FIXTURE_COOKIE, 'domain': '.baidu.com', 'name': 'BDUSS', 'value': 'baidu-fixture'}}
            for key, row in rows.items():
                cache.save(key, [row])
            cache.save_aliyun(ALIYUN_FIXTURE)
            # Old Aliyun cookies are neither used to identify a reusable session nor passed to the DLL.
            cache.save('aliyun', [{**FIXTURE_COOKIE, 'domain': '.alipan.com', 'value': 'old-ali-fixture'}])
            for alias, key in (('夸父', 'quark'), ('优汐', 'uc'), ('嘟嘟', 'baidu'), ('阿狸', 'aliyun')):
                self.assertEqual(cache.session_path(alias), cache.session_path(key))
                self.assertEqual(CloudCache(folder).load_session(alias),
                                 ALIYUN_FIXTURE if key == 'aliyun' else [rows[key]])
            original_files = sorted(Path(folder).iterdir())
            args = argparse.Namespace(native_only=True, reuse_cloud_cookies=True, cloud_cache_dir=folder)
            spec = {'androidChoice': True, 'selected': 1,
                    'items': ['夸父扫码登录', '优汐扫码登录', '嘟嘟扫码登录', '阿狸扫码登录', '其它']}
            cached_names = ('夸克网盘', 'UC 网盘', '百度网盘', '阿里云盘')
            action = {'button': 'select', 'values': {'index': 3}}

            def no_media(*_args, relay, dialog_handler, **_kwargs):
                self.assertEqual(relay.cloud_cookies, list(rows.values()))
                # The two providers have a cookie with the same name; only the request origin can select it.
                self.assertEqual(playback_cookie_header(relay.cloud_cookies, 'https://drive.uc.cn/api/'),
                                 '__puus=uc-fixture')
                self.assertEqual(playback_cookie_header(relay.cloud_cookies, 'https://www.alipan.com/api/'), '')
                self.assertEqual(dialog_handler(spec), action)
                raise AnalysisCancelled()

            dialog = Mock(return_value=action)
            with patch('analyze_source.analyze', side_effect=no_media), patch('analyze_source.launch_potplayer') as launch:
                with self.assertRaises(AnalysisCancelled):
                    run_playback(None, args, None, {}, Mock(), Mock(), Mock(), dialog_handler=dialog)
                launch.assert_not_called()
            offered = dialog.call_args.args[0]
            self.assertEqual(offered['selected'], 1)
            self.assertEqual(offered['items'], [f'{alias}（{name}） · 有缓存'
                                                for alias, name in zip(spec['items'], cached_names)] + ['其它'])
            self.assertEqual(sorted(Path(folder).iterdir()), original_files)

    def test_aliyun_only_reads_official_origin_and_login_fields(self):
        foreign = Mock(url='https://www.alipan.com.example.test/drive')
        official = Mock(url=ALIYUN_ORIGIN + '/drive')
        official.evaluate.return_value = {**ALIYUN_FIXTURE, 'unrelated': 'not part of the cache'}
        context = SimpleNamespace(pages=[SimpleNamespace(frames=[foreign, official])])
        self.assertEqual(read_aliyun_session(context), ALIYUN_FIXTURE)
        foreign.evaluate.assert_not_called()
        official.evaluate.return_value = {'token': '{"access_token":"missing refresh"}'}
        self.assertIsNone(read_aliyun_session(context))

    def test_aliyun_restore_isolated_and_returns_renewed_session(self):
        browser, context, page = Mock(), Mock(), Mock(url=ALIYUN_ORIGIN + '/drive')
        browser.new_context.return_value = context
        context.new_page.return_value = page
        renewed = {**ALIYUN_FIXTURE, 'cna': 'renewed-device'}

        def watch(_event, receive):
            receive(SimpleNamespace(ok=True, url='https://user.aliyundrive.com.evil.test/v2/user/get',
                                    json=Mock(side_effect=AssertionError('unexpected host'))))
            receive(SimpleNamespace(ok=True, url='https://user.aliyundrive.com/v2/user/get',
                                    json=lambda: {'user_id': 'fixture'}))

        context.on.side_effect = watch
        with patch('source_cloud_login.read_aliyun_session', return_value=renewed):
            self.assertEqual(verify_aliyun_session(ALIYUN_FIXTURE, browser, threading.Event()), (True, renewed))
        state = browser.new_context.call_args.kwargs['storage_state']
        self.assertEqual(state['cookies'], [])
        self.assertEqual(state['origins'], [{'origin': ALIYUN_ORIGIN, 'localStorage': [
            {'name': name, 'value': value} for name, value in ALIYUN_FIXTURE.items()]}])
        context.close.assert_called_once()

    def test_aliyun_scan_and_queue_save_only_after_verification(self):
        cache, verify = Mock(), Mock(side_effect=[(False, None), (True, ALIYUN_FIXTURE)])
        with patch('source_cloud_login.read_aliyun_session', return_value=ALIYUN_FIXTURE):
            self.assertTrue(wait_for_cloud_save('aliyun', cache, Mock(), Mock(), Mock(), threading.Event(),
                                               threading.Event(), Mock(), Mock(), capture=Mock(return_value=b'qr'),
                                               poll_interval=0, verify_aliyun=verify))
        cache.save.assert_not_called()
        cache.save_aliyun.assert_called_once_with(ALIYUN_FIXTURE)
        renewed = {**ALIYUN_FIXTURE, 'cna': 'renewed-device'}
        cache.reset_mock()
        cache.load_aliyun.return_value = ALIYUN_FIXTURE
        scan = Mock()
        self.assertTrue(process_cloud_queue(('aliyun',), cache, threading.Event(), Mock(), Mock(), scan,
                                            check_existing=True, verify_aliyun=Mock(return_value=(True, renewed))))
        cache.save_aliyun.assert_called_once_with(renewed)
        scan.assert_not_called()

    @unittest.skipUnless(os.name == 'nt', 'Windows DPAPI')
    def test_aliyun_cache_dpapi_round_trip_not_exposed_to_cookie_consumers(self):
        with tempfile.TemporaryDirectory() as folder:
            cache = CloudCache(folder)
            self.assertIsNone(cache.load_aliyun())
            cache.save_aliyun(ALIYUN_FIXTURE)
            self.assertNotIn(b'fixture-refresh', cache.aliyun_path().read_bytes())
            self.assertEqual(CloudCache(folder).load_aliyun(), ALIYUN_FIXTURE)
            self.assertEqual(cache.load('aliyun'), [])
            args = argparse.Namespace(reuse_cloud_cookies=True, cloud_cache_dir=folder)
            self.assertEqual(load_cloud_cookies(args, {'说明': []}), [])
            cache.delete('aliyun')
            self.assertIsNone(cache.load_aliyun())

    @unittest.skipUnless(os.name == 'nt', 'Windows DPAPI')
    def test_cloud_cache_failed_staging_preserves_previous_file(self):
        with tempfile.TemporaryDirectory() as folder:
            cache = CloudCache(folder)
            cache.save('quark', [FIXTURE_COOKIE])
            with patch.object(cache, '_read', return_value=[]):
                with self.assertRaises(ValueError):
                    cache.save('quark', [{**FIXTURE_COOKIE, 'value': 'new-session'}])
            self.assertEqual(cache.load('quark'), [FIXTURE_COOKIE])
            self.assertEqual(list(Path(folder).iterdir()), [cache.path('quark')])

    @unittest.skipUnless(os.name == 'nt', 'Windows DPAPI')
    def test_cross_process_and_channel_cookie_reuse(self):
        with tempfile.TemporaryDirectory() as folder:
            cache = CloudCache(folder)
            cache.save('quark', [FIXTURE_COOKIE])
            self.assertNotIn(b'test-session', cache.path('quark').read_bytes())
            args = argparse.Namespace(reuse_cloud_cookies=True, cloud_cache_dir=folder)
            for channel in ('channel-a', 'channel-b'):
                self.assertEqual(load_cloud_cookies(args, {'频道': channel, '说明': []}), [FIXTURE_COOKIE])
            subprocess.run([sys.executable, '-B', '-c',
                            'from source_cloud_login import CloudCache; import sys; '
                            'assert CloudCache(sys.argv[1]).load("quark")[0]["value"] == "test-session"', folder],
                           cwd=Path(__file__).parent, check=True, timeout=10)
            self.assertEqual(cache.load('baidu'), [])
            cache.delete('quark')
            self.assertEqual(cache.load('quark'), [])

    def test_dll_export_and_isolated_cache_configuration(self):
        dll = os.environ.get('TVBOX_DLL')
        if not dll:
            self.skipTest('set TVBOX_DLL to the rebuilt DLL')
        engine = NativeEngine(Path(dll).resolve())
        try:
            self.assertIsNotNone(engine.cloud)
            self.assertNotEqual(engine.cloud(engine.handle, b'{}'), 0)
            self.assertEqual(engine.cloud(engine.handle, json.dumps([FIXTURE_COOKIE]).encode()), 0)
            self.assertEqual(engine.cloud(engine.handle, b'[]'), 0)
        finally:
            engine.close()

    @unittest.skipUnless(os.environ.get('TVBOX_SCHEDULED_POLL_JAR'), 'assemble ScheduledPollSpider.smali into a DEX JAR')
    def test_native_periodic_polling_cancel_and_host_call_cleanup(self):
        dll = os.environ.get('TVBOX_DLL')
        if not dll:
            self.skipTest('set TVBOX_DLL to the rebuilt DLL')
        carrier = str(Path(os.environ['TVBOX_SCHEDULED_POLL_JAR']).resolve())
        config = {'sites': [{'key': 'probe', 'type': 3, 'api': 'csp_ScheduledPollSpider', 'jar': carrier}]}
        script = Path(__file__).with_name('source_probe_runtime.py').resolve()
        with tempfile.TemporaryDirectory() as temp:
            session = Session([sys.executable, script, Path(dll).resolve()], Path(temp) / 'stderr')
            try:
                ok, error = session.call('__warm__', [config, '', 3000, temp, 'off'], 5)
                self.assertTrue(ok, error)
                self.assertEqual(session.call('playerContent', ['fixture-line', 'repeat', ''], 3), (True, 'confirmed'))
                self.assertEqual(session.call('playerContent', ['fixture-line', 'reuse', ''], 3), (True, 'terminated'))
            finally:
                session.close()

    @unittest.skipUnless(os.environ.get('TVBOX_PLAYBACK_STATE_JAR'), 'assemble PlaybackStateSpider.smali into a DEX JAR')
    def test_native_worker_delivers_choices_and_bitmap_without_blocking_spider(self):
        dll = os.environ.get('TVBOX_DLL')
        if not dll:
            self.skipTest('set TVBOX_DLL to the rebuilt DLL')
        carrier = str(Path(os.environ['TVBOX_PLAYBACK_STATE_JAR']).resolve())
        config = {'sites': [{'key': 'probe', 'type': 3, 'api': 'csp_Cloud_quark', 'jar': carrier}]}
        seen = []

        def dialog(spec):
            seen.append(spec)
            if spec.get('androidChoice'):
                return {'button': 'select', 'values': {'index': 1}}
            return None

        script = Path(__file__).with_name('source_probe_runtime.py').resolve()
        with tempfile.TemporaryDirectory() as temp:
            session = Session([sys.executable, script, Path(dll).resolve()], Path(temp) / 'stderr',
                              dialog_handler=dialog)
            try:
                self.assertTrue(session.call('__warm__', [config, '', 3000, temp, 'off'], 5)[0])
                ok, result = session.call('playerContent', ['fixture-line', 'fixture-dialog-id', ''], 5)
                self.assertTrue(ok, result)
                self.assertEqual(json.loads(result), {'choice': 1, 'dismissed': False})
                self.assertEqual(len(seen), 2)
                self.assertEqual(seen[0]['items'], ['First', 'Second'])
                self.assertEqual(seen[0]['selected'], -1)
                self.assertTrue(seen[1]['androidImage'])
                self.assertEqual((seen[1]['width'], seen[1]['height']), (2, 1))
                self.assertEqual(base64.b64decode(seen[1]['rgb']), b'\x00\x00\x00\xff\xff\xff')
                session.dialog_handler = lambda _: {'button': 'select', 'values': {'index': 2}}
                self.assertFalse(session.call('playerContent', ['fixture-line', 'fixture-dialog-id', ''], 5)[0])
                session.dialog_handler = lambda _: None
                self.assertFalse(session.call('playerContent', ['fixture-line', 'fixture-dialog-id', ''], 5)[0])
            finally:
                session.close()

    @unittest.skipUnless(os.environ.get('TVBOX_PLAYBACK_STATE_JAR'), 'assemble PlaybackStateSpider.smali into a DEX JAR')
    def test_native_player_does_not_change_spider_owned_state(self):
        dll = os.environ.get('TVBOX_DLL')
        if not dll:
            self.skipTest('set TVBOX_DLL to the rebuilt DLL')
        jar = Path(os.environ['TVBOX_PLAYBACK_STATE_JAR']).resolve()
        config = {'sites': [{'key': 'probe', 'type': 3, 'api': 'csp_Cloud_quark', 'jar': str(jar)}]}
        engine = NativeEngine(Path(dll).resolve())
        try:
            ok, result = engine.call('__warm__', [config, '', 3000, None, 'off'])
            self.assertTrue(ok, result)
            ok, result = engine.call('playerContent', ['fixture-line', 'fixture-id', ''])
            self.assertTrue(ok, result)
            self.assertEqual(json.loads(result), {'state': 'preserved'})
            ok, result = engine.call('playerContent', ['fixture-line', 'fixture-dialog-id', ''])
            self.assertFalse(ok, result)
            self.assertIn('Android 单选对话框', result)
            ok, result = engine.call('playerContent', ['fixture-line', 'fixture-id', ''])
            self.assertTrue(ok, result)
            self.assertEqual(json.loads(result), {'state': 'preserved'})
            ok, result = engine.call('homeContent', [1])
            self.assertTrue(ok, result)
            self.assertEqual(json.loads(result), {'leadingZeros': True})
        finally:
            engine.close()


    @unittest.skipUnless(os.environ.get('TVBOX_INVOKE_SUPER_JAR'), 'assemble InvokeSuperSpider.smali into a DEX JAR')
    def test_native_invoke_super_from_owner_reference_uses_host_spider_base(self):
        dll = os.environ.get('TVBOX_DLL')
        if not dll:
            self.skipTest('set TVBOX_DLL to the rebuilt DLL')
        jar = Path(os.environ['TVBOX_INVOKE_SUPER_JAR']).resolve()
        config = {'sites': [{'key': 'probe', 'type': 3, 'api': 'csp_InvokeSuperSpider', 'jar': str(jar)}]}
        with tempfile.TemporaryDirectory() as cache:
            engine = NativeEngine(Path(dll).resolve())
            try:
                ok, result = engine.call('__warm__', [config, '', 3000, cache, 'off'])
                self.assertTrue(ok, result)
                ok, result = engine.call('homeContent', [1])
                self.assertTrue(ok, result)
                self.assertEqual(json.loads(result), {'initialized': True})
            finally:
                engine.close()


if __name__ == '__main__':
    unittest.main(verbosity=2)
