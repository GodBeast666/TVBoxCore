import io
import json
import unittest
from email.message import Message
from http.cookiejar import Cookie
from unittest.mock import Mock, patch
from urllib.parse import parse_qs, urlsplit
from urllib.request import Request

from source_baidu_playback import (API_UA, MEDIA_UA, BaiduMediaRedirect, BaiduPlayback, BaiduPlaybackError,
                                   BaiduSharedFile, baidu_episode, baidu_share_link, share_page_files)
from source_playback import Episode
from analyze_source import resolve_reference_playback
from audit_analyzer_playback import choose_audit_episode


class Reply(io.BytesIO):
    def __init__(self, body, status=200, **headers):
        super().__init__(body)
        self.status = status
        self.headers = Message()
        for key, value in headers.items():
            self.headers[key] = value


class BaiduPlaybackTests(unittest.TestCase):
    def make_resolver(self):
        with patch('source_baidu_playback.CloudCache') as cache:
            cache.return_value.load.return_value = [dict(name='BDUSS', value='fixture', domain='.baidu.com',
                                                          path='/', expires=-1)]
            resolver = BaiduPlayback(None, Mock(), Mock())
            cache.return_value.load.assert_called_once_with('baidu')
        resolver.api = Mock()
        resolver.media = Mock()
        return resolver

    def test_audit_can_select_each_file_without_falling_back(self):
        episodes = [Episode('其他', '备用', 'other'), Episode('百度分享', '01', 'first'),
                    Episode('百度分享', '02', 'second')]
        for ordinal, expected in enumerate(episodes[1:]):
            row = {}
            self.assertEqual(choose_audit_episode(episodes, 1, ordinal, row), expected)
            self.assertEqual((row['episode_index'], row['episode_count']), (ordinal, 2))
        with self.assertRaisesRegex(ValueError, '不在所选线路'):
            choose_audit_episode(episodes, 1, 2, {})

    def test_exact_share_descriptor(self):
        row = {'share_id': 123, 'uk': '456', 'fs_id': '789', 'seKey': 'a%2Bb', 'isdir': '0'}

        def parse(line='嘟嘟无限', **changes):
            return baidu_episode(Episode(line, '01', json.dumps({**row, **changes})))

        self.assertEqual(parse(), BaiduSharedFile('123', '456', '789', 'a+b'))
        self.assertIsNone(parse(line='夸父智'))
        self.assertIsNone(parse(flag='uc'))
        self.assertIsNone(parse(isdir=1))
        self.assertIsNone(parse(fs_id=True))
        self.assertIsNone(parse(seKey='%0d%0a'))
        self.assertIsNone(baidu_episode(Episode('嘟嘟无限', '01', 'https://pan.baidu.com/s/opaque')))

    @staticmethod
    def share_page():
        return '<script>window.locals.mset(' + json.dumps({'shareid': 123, 'share_uk': '456', 'file_list': [
            {'isdir': 1, 'fs_id': 3, 'server_filename': 'folder.mp4'},
            {'isdir': 0, 'server_filename': 'missing-id.mp4'},
            {'isdir': 0, 'fs_id': 789, 'server_filename': '01.mkv'},
            {'isdir': '0', 'fs_id': 790, 'server_filename': '02.mp4'},
        ]}) + ');</script>'

    def test_share_link_accepts_only_official_share_and_unambiguous_code(self):
        url = 'https://pan.baidu.com/s/1shared_demo?pwd=AB12'
        self.assertEqual(baidu_share_link(url).password, 'AB12')
        for bad in (url.replace('pan.baidu.com', 'pan.baidu.com.example.test'),
                    url.replace('/s/', '/api/'), url.replace('https:', 'http:'),
                    url + '&pwd=AB12', url.replace('AB12', '%0d%0a')):
            with self.subTest(bad=bad):
                self.assertIsNone(baidu_share_link(bad))

    def test_share_inventory_uses_structural_file_ids_and_selected_file(self):
        items = share_page_files(self.share_page(), 'key')
        self.assertEqual([(name, file.fsid) for name, file in items], [('01.mkv', '789'), ('02.mp4', '790')])
        resolver = Mock()
        resolver.list_shared_videos.return_value = items
        resolver.play.return_value = ('https://d.pcs.baidu.com/selected', {})
        probe = Mock()
        probe.call.return_value = {'状态': '空字符串'}, None
        url = 'https://pan.baidu.com/s/1shared_demo?pwd=AB12'
        result = resolve_reference_playback(probe, '', ({'vod_id': url}, lambda eps: eps[1]), Mock(), Mock(),
                                  baidu_resolver=lambda: resolver)
        self.assertEqual(result, resolver.play.return_value)
        resolver.play.assert_called_once_with(items[1][1])
        probe.call.assert_called_once_with('detailContent', ['', url])

    def test_fetch_password_share_keeps_response_cookie_in_operation(self):
        resolver = self.make_resolver()
        browser = Mock()
        result_cookie = Cookie(0, 'BDCLND', 'temporary%2Bkey', None, False, 'pan.baidu.com', False, False,
                               '/', True, True, None, True, None, None, {}, False)
        seen = []

        def opener(*handlers):
            cookie_jar = handlers[-1].cookiejar

            def open_request(request, timeout):
                seen.append(request)
                if request.get_method() == 'POST':
                    self.assertEqual(parse_qs(request.data.decode())['pwd'], ['AB12'])
                    cookie_jar.set_cookie(result_cookie)
                    return Reply(b'{"errno":0}')
                if '/share/init?' in request.full_url:
                    return Reply(b'{"t":1700000000000}')
                self.assertIn('BDCLND=temporary%2Bkey', request.get_header('Cookie'))
                return Reply(self.share_page().encode())

            browser.open.side_effect = open_request
            return browser

        with patch('source_baidu_playback.build_opener', side_effect=opener):
            items = resolver.list_shared_videos(baidu_share_link('https://pan.baidu.com/s/1shared_demo?pwd=AB12'))
        self.assertEqual([file.sekey for _, file in items], ['temporary+key'] * 2)
        self.assertEqual([urlsplit(r.full_url).hostname for r in seen], ['pan.baidu.com'] * 3)
        self.assertEqual([row['name'] for row in resolver.rows], ['BDUSS'])

    def test_single_folder_is_listed_with_scoped_share_session(self):
        resolver = self.make_resolver()
        browser = Mock()
        seen = []
        root = {'shareid': '123', 'share_uk': '456', 'file_list': [
            {'isdir': 1, 'fs_id': 700, 'server_filename': '课程', 'path': '/share-root/课程'},
        ]}
        child = {'errno': 0, 'list': [{'isdir': 0, 'fs_id': 789, 'server_filename': '01.mp4'}]}

        def opener(*handlers):
            cookie_jar = handlers[-1].cookiejar

            def open_request(request, timeout):
                parts = urlsplit(request.full_url)
                seen.append(parts.path)
                if parts.path.startswith('/s/'):
                    cookie_jar.set_cookie(Cookie(0, 'BDCLND', 'temporary', None, False, 'pan.baidu.com',
                                                False, False, '/', True, True, None, True, None, None, {}, False))
                    return Reply(('<script>window.context=' + json.dumps(root) + ';</script>').encode())
                self.assertEqual(parts.path, '/share/list')
                query = parse_qs(parts.query)
                self.assertEqual((query['shareid'], query['uk'], query['dir']), (['123'], ['456'], ['/share-root/课程']))
                self.assertIn('BDCLND=temporary', request.get_header('Cookie'))
                return Reply(json.dumps(child).encode())

            browser.open.side_effect = open_request
            return browser

        with patch('source_baidu_playback.build_opener', side_effect=opener):
            items = resolver.list_shared_videos(baidu_share_link('https://pan.baidu.com/s/1shared_demo'))
        self.assertEqual(items, [('01.mp4', BaiduSharedFile('123', '456', '789', 'temporary'))])
        self.assertEqual(seen, ['/s/1shared_demo', '/share/list'])

    def test_resolve_retry_exact_match_then_first_read_and_seek(self):
        resolver = self.make_resolver()
        url = 'https://pan.baidu.com/share/media?sign=fixture'
        docs = [{'errno': 0, 'data': {'fields': {'uid': 321}}}, {'errno': -7}, {'errno': 0, 'list': [
            {'fs_id': 111, 'isdir': 0, 'dlink': 'https://d.pcs.baidu.com/wrong'},
            {'fs_id': 789, 'isdir': 0, 'dlink': url}]}]
        resolver.api.open.side_effect = [Reply(json.dumps(d).encode()) for d in docs]
        resolver.media.open.side_effect = [Reply(b'x', 206, **{'Content-Type': 'video/mp4', 'Content-Range':
                                f'bytes {offset}-{offset}/2000000'}) for offset in (0, 1048576)]
        chosen, headers = resolver.play(BaiduSharedFile('123', '456', '789', 'a+b'))
        self.assertEqual((chosen, headers['User-Agent']), (url, MEDIA_UA))
        self.assertIn('BDCLND=a%2Bb', headers['Cookie'])
        requests = [c.args[0] for c in resolver.api.open.call_args_list]
        self.assertNotIn('BDCLND', requests[0].get_header('Cookie'))
        self.assertEqual({r.get_header('User-agent') for r in requests}, {API_UA})
        queries = [parse_qs(urlsplit(r.full_url).query) for r in requests[1:]]
        self.assertEqual([q['shareid'][0] for q in queries], ['123', '456'])
        self.assertEqual([q['fid'][0] for q in queries], ['789', '789'])
        self.assertEqual([q['sekey'][0] for q in queries], ['a+b', 'a+b'])
        self.assertEqual([c.args[0].get_header('Range') for c in resolver.media.open.call_args_list],
                         ['bytes=0-0', 'bytes=1048576-1048576'])

    def test_reject_wrong_range_and_unrelated_redirect(self):
        resolver = self.make_resolver()
        resolver.media.open.return_value = Reply(b'x', 206, **{'Content-Type': 'video/mp4',
                                                               'Content-Range': 'bytes 0-0/2000000'})
        with self.assertRaisesRegex(BaiduPlaybackError, 'Range'):
            resolver.verify_range('https://pan.baidu.com/media', {}, 3)
        handler = BaiduMediaRedirect()
        request = Request('https://pan.baidu.com/media', headers={'Cookie': 'BDUSS=fixture', 'User-Agent': MEDIA_UA,
                                                                  'Range': 'bytes=3-3', 'Referer': 'https://pan.baidu.com/'})
        cross = handler.redirect_request(request, None, 302, '', {}, 'https://cache.baidupcs.com/video')
        self.assertIsNone(cross.get_header('Cookie'))
        self.assertEqual(cross.get_header('User-agent'), MEDIA_UA)
        self.assertEqual(cross.get_header('Range'), 'bytes=3-3')
        with self.assertRaises(BaiduPlaybackError):
            handler.redirect_request(request, None, 302, '', {}, 'https://baidupcs.com.example.test/video')


if __name__ == '__main__':
    unittest.main(verbosity=2)
