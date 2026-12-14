import io
import json
import unittest
from contextlib import ExitStack
from email.message import Message
from pathlib import Path
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import Mock, patch
from urllib.error import HTTPError

from analyze_source import run_playback
from source_baidu_playback import (BaiduBareRedirect, BaiduPlayback, BaiduPlaybackError,
                                   BaiduSharedFile)
from source_cancellation import AnalysisCancelled


class Reply(io.BytesIO):
    def __init__(self, request, byte=b'x', shift=0, total=2000000):
        start, end = map(int, request.get_header('Range').removeprefix('bytes=').split('-'))
        super().__init__(byte * (end - start + 1))
        self.status = 206
        self.headers = Message()
        self.headers['Content-Type'] = 'application/octet-stream'
        self.headers['Content-Range'] = f'bytes {start + shift}-{end + shift}/{total}'


class BaiduHandoffTests(unittest.TestCase):
    def source(self):
        url = 'https://d.pcs.baidu.com/media?sign=fixture-secret'
        with patch('source_baidu_playback.CloudCache') as cache:
            cache.return_value.load.return_value = [dict(name='BDUSS', value='fixture', domain='.baidu.com',
                                                          path='/', expires=-1)]
            resolver = BaiduPlayback(None, Mock(), Mock())
        resolver.request = Mock(side_effect=[{'errno': 0, 'data': {'fields': {'uid': 321}}},
                                             {'errno': 0, 'list': [{'fs_id': 789, 'isdir': 0, 'dlink': url}]}])
        resolver.verify_range = Mock(return_value=2000000)
        return resolver.play(BaiduSharedFile('123', '456', '789', 'a+b'))

    def handoff(self, source, bare, reference, check_cancel=lambda: None):
        with (TemporaryDirectory() as directory, ExitStack() as resources,
              patch('analyze_source.analyze', return_value=source),
              patch('analyze_source.PlaybackRelay') as relay_type, patch('analyze_source.launch_potplayer') as launch,
              patch('source_baidu_playback.build_opener', side_effect=[bare, reference]) as make_opener):
            relay = relay_type.return_value
            relay.keep_reference = False
            relay.resources = resources
            relay.register.return_value = 'http://127.0.0.1:1234/fixture'
            diagnostic = Path(directory) / 'handoff.json'
            try:
                result = run_playback(None, SimpleNamespace(native_only=False), 'player', {}, Mock(), Mock(),
                                      check_cancel, diagnostic_path=diagnostic)
            except AnalysisCancelled:
                self.assertEqual(json.loads(diagnostic.read_text(encoding='utf-8'))['outcome'], 'cancelled')
                launch.assert_not_called()
                relay.register.assert_not_called()
                relay.close.assert_called_once_with()
                raise
            data = diagnostic.read_text(encoding='utf-8')
            self.assertNotIn('fixture-secret', data)
            return result, relay, launch, make_opener, json.loads(data)

    def test_handoff_passes_original_entry_without_headers_or_cdn_url(self):
        source = self.source()
        bare, reference = Mock(), Mock()
        bare.open.side_effect = reference.open.side_effect = lambda request, **_: Reply(request)
        result, relay, launch, make_opener, diagnostic = self.handoff(source, bare, reference)
        self.assertIsNone(result)
        relay.register.assert_not_called()
        relay.close.assert_called_once_with()
        launch.assert_called_once_with('player', source[0])
        self.assertEqual(diagnostic['baidu_handoff'], {'mode': 'direct'})
        handler = make_opener.call_args_list[0].args[1]
        self.assertIsInstance(handler, BaiduBareRedirect)
        self.assertEqual(len(make_opener.call_args_list[0].args), 2)
        requests = [r.args[0] for r in bare.open.call_args_list]
        self.assertEqual([r.full_url for r in requests], [source[0]] * 2)
        self.assertEqual([r.get_header('Range') for r in requests], ['bytes=0-511', 'bytes=1048576-1049087'])
        for request in requests:
            self.assertEqual(set(request.headers), {'Range', 'Accept-encoding'})
        target = handler.redirect_request(requests[1], None, 302, '', {}, 'https://cache.baidupcs.com/video')
        self.assertEqual(target.get_header('Range'), 'bytes=1048576-1049087')
        self.assertNotIn('Cookie', target.headers)
        for target in ('http://cache.baidupcs.com/video', 'https://pan.baidu.com/video',
                       'https://cache.baidupcs.com.example.test/video'):
            with self.assertRaises(BaiduPlaybackError):
                handler.redirect_request(requests[1], None, 302, '', {}, target)

    def test_handoff_falls_back_on_http_wrong_bytes_range_or_size(self):
        source = self.source()
        for failure, reason in (('403', 'http'), ('different', 'reference_mismatch'),
                                ('range', 'invalid_response'), ('size', 'size_mismatch'),
                                ('timeout', 'request_failed')):
            with self.subTest(failure=failure):
                bare, reference = Mock(), Mock()

                def bare_reply(request, **_):
                    if request.get_header('Range') == 'bytes=0-511':
                        return Reply(request)
                    if failure == '403':
                        raise HTTPError(source[0], 403, '', None, None)
                    if failure == 'timeout':
                        raise TimeoutError
                    return Reply(request, shift=failure == 'range', total=2000000 + (failure == 'size'))

                bare.open.side_effect = bare_reply
                reference.open.side_effect = lambda request, **_: Reply(
                    request, b'y' if failure == 'different' and request.get_header('Range') != 'bytes=0-511' else b'x')
                result, relay, launch, _, diagnostic = self.handoff(source, bare, reference)
                self.assertIs(result, relay)
                relay.register.assert_called_once_with(*source)
                launch.assert_called_once_with('player', relay.register.return_value)
                self.assertEqual(diagnostic['baidu_handoff']['mode'], 'relay')
                self.assertEqual(diagnostic['baidu_handoff']['probe'], 'seek')
                self.assertEqual(diagnostic['baidu_handoff']['reason'], reason)
                if failure == '403':
                    self.assertEqual(diagnostic['baidu_handoff']['http_status'], 403)

    def test_spider_pair_does_not_qualify_even_with_same_url(self):
        source = tuple(self.source())
        _, relay, launch, make_opener, diagnostic = self.handoff(source, Mock(), Mock())
        relay.register.assert_called_once_with(*source)
        launch.assert_called_once_with('player', relay.register.return_value)
        make_opener.assert_not_called()
        self.assertNotIn('baidu_handoff', diagnostic)

    def test_cancel_after_network_failure_prevents_fallback_and_launch(self):
        source = self.source()
        bare, reference = Mock(), Mock()
        bare.open.side_effect = HTTPError(source[0], 403, '', None, None)

        def check():
            if bare.open.called:
                raise AnalysisCancelled

        with self.assertRaises(AnalysisCancelled):
            self.handoff(source, bare, reference, check)
        reference.open.assert_not_called()
