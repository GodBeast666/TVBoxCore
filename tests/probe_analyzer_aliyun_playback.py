import io
import unittest
from email.message import Message
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch
from urllib.error import HTTPError
from urllib.request import ProxyHandler, build_opener

import analyze_source as analyzer
from source_aliyun_catalog import AliyunVideo, aliyun_cdn_url
from source_aliyun_playback import AliyunPreviewSource
from source_cancellation import AnalysisCancelled
from source_inventory import Channel
from source_playback import PlaybackRelay, item_can_play


LINK = 'https://www.alipan.com/s/Test123'
CDN = 'https://cdn.aliyundrive.net'
HLS = CDN + '/clip.m3u8?fixture=1'
MANIFEST = b'#EXTM3U\n#EXTINF:3,\nzero.ts\n#EXTINF:3,\nmid.ts\n#EXT-X-ENDLIST\n'


class Response(io.BytesIO):
    def __init__(self, url, body, mime):
        super().__init__(body)
        self.code, self.url = 200, url
        self.headers = Message()
        self.headers['Content-Type'] = mime
        self.headers['Content-Length'] = str(len(body))


class AliyunPlaybackTests(unittest.TestCase):
    def test_mock_handoff_resolves_last_selection_and_samples_relay(self):
        channel = Channel((), '', {'type': 0}, '', direct_kind='CMS')
        args = SimpleNamespace(native_only=False, reuse_cloud_cookies=True, allow_cloud_transfers=False,
                               cloud_cache_dir=Path("fixture-cache"))
        item = {'vod_url': LINK}
        self.assertTrue(item_can_play(item))
        videos = [AliyunVideo('first', ('one.mov',), 42), AliyunVideo('second', ('two.mp4',), 84)]
        seen = []

        def upstream(request, **_):
            url = request.full_url
            self.assertIsNone(request.get_header('Cookie'))
            self.assertEqual(request.get_header('Referer'), 'https://www.alipan.com/')
            seen.append(url)
            return (Response(url, MANIFEST, 'application/vnd.apple.mpegurl') if url == HLS else
                    Response(url, b'\x47' * 1024, 'video/mp2t'))

        with (patch.object(analyzer, 'load_cloud_cookies', return_value=[]),
              patch.object(analyzer, 'AliyunShareCatalog') as catalog,
              patch.object(analyzer, 'aliyun_share_preview', return_value=AliyunPreviewSource(HLS)) as preview,
              patch.object(analyzer, 'launch_potplayer') as launch,
              patch('source_playback.build_opener', return_value=Mock(open=upstream))):
            catalog.return_value.catalog.return_value = videos
            relay = analyzer.run_playback(channel, args, Path('mock.exe'), item, lambda choices: choices[-1],
                                          lambda *_: None, lambda: None)
            try:
                self.assertIs(preview.call_args.args[2], videos[-1])
                self.assertEqual(seen, [HLS, CDN + '/zero.ts', CDN + '/mid.ts'])
                launch.assert_called_once()
                self.assertTrue(launch.call_args.args[1].startswith('http://127.0.0.1:'))
            finally:
                relay.close()

    def test_scoped_manifest_blocks_external_segment_and_redirect(self):
        for body in (b'#EXTM3U\nhttps://fixture.invalid/a.ts\n', None):
            with self.subTest(body=body):
                relay = PlaybackRelay()
                try:
                    if body is None:
                        headers = Message()
                        headers['Location'] = 'https://fixture.invalid/a.ts'
                        relay.scoped_opener.open = Mock(side_effect=HTTPError(HLS, 302, 'fixture', headers, io.BytesIO()))
                    else:
                        relay.scoped_opener.open = Mock(return_value=Response(HLS, body, 'application/vnd.apple.mpegurl'))
                    url = relay.register(HLS, {}, scope=aliyun_cdn_url)
                    with self.assertRaises(HTTPError) as error:
                        build_opener(ProxyHandler({})).open(url)
                    self.assertEqual(error.exception.code, 502)
                    error.exception.close()
                    self.assertEqual(len(relay.routes), 1)
                finally:
                    relay.close()

    def test_picker_cancellation_does_not_open_session(self):
        with (patch.object(analyzer, 'AliyunShareCatalog') as catalog,
              patch.object(analyzer, 'aliyun_share_preview') as preview):
            catalog.return_value.catalog.return_value = [AliyunVideo('first', ('one.mov',), 42)]
            with self.assertRaises(AnalysisCancelled):
                analyzer.resolve_aliyun_share(LINK, Mock(side_effect=AnalysisCancelled), None,
                                               lambda *_: None, lambda: None)
            preview.assert_not_called()

    def test_spider_share_return_routes_without_parsing_webpage(self):
        probe = Mock()
        probe.call.return_value = ({'状态': 'JSON'}, {'url': LINK, 'parse': 1})
        route = Mock(return_value=AliyunPreviewSource(HLS))
        request = ({'vod_play_url': '高清$opaque', 'vod_play_from': '阿狸'}, lambda choices: choices[0])
        self.assertEqual(analyzer.resolve_reference_playback(probe, '', request, lambda *_: None,
                                                  lambda: None, aliyun_resolver=route), AliyunPreviewSource(HLS))
        route.assert_called_once_with(LINK)
