import unittest
from unittest.mock import Mock

from source_aliyun_catalog import (AliyunCatalogError, AliyunShareCatalog, LIST_PATH, TOKEN_PATH,
                                   aliyun_preview_urls, aliyun_share_link)


LINK = 'https://www.alipan.com/s/Test123'
TOKEN = {'share_token': 'fixture-share-token'}


def file(file_id='file1'):
    return {'type': 'file', 'name': 'clip.mp4', 'file_id': file_id, 'size': 1024}


def page(*items, marker=''):
    return {'items': list(items), 'next_marker': marker}


class AliyunCatalogTests(unittest.TestCase):
    def adapter(self, *responses):
        catalog = AliyunShareCatalog(lambda: None)
        catalog._post = Mock(side_effect=responses)
        return catalog

    def test_link_scope(self):
        self.assertEqual(aliyun_share_link(LINK + '/folder/abc?pwd=12ab'), ('Test123', 'abc', '12ab'))
        for link in (LINK + '?pwd=abc&password=abc', LINK + '%2fextra', LINK.replace('https:', 'http:'),
                     LINK.replace('www.alipan.com', 'www.alipan.com.evil'),
                     LINK.replace('www.alipan.com', 'example.com@www.alipan.com')):
            with self.subTest(link=link):
                self.assertIsNone(aliyun_share_link(link))

    def test_folder_pagination_retains_exact_ids_for_same_name(self):
        folder = {'type': 'folder', 'file_id': 'folder1', 'name': 'season'}
        adapter = self.adapter(TOKEN, page(folder, marker='next'), page(file()), page(file('file2')))
        videos = adapter.catalog(LINK)
        self.assertEqual([(v.file_id, v.parts, v.size) for v in videos],
                         [('file1', ('clip.mp4',), 1024), ('file2', ('season', 'clip.mp4'), 1024)])
        calls = [call.args for call in adapter._post.call_args_list]
        self.assertEqual(calls[0], (TOKEN_PATH, {'share_id': 'Test123', 'share_pwd': ''}))
        self.assertTrue(all(call[0] == LIST_PATH and call[2] == TOKEN['share_token'] for call in calls[1:]))
        self.assertEqual(calls[2][1]['marker'], 'next')
        self.assertEqual(calls[3][1]['parent_file_id'], 'folder1')

    def test_duplicate_and_repeating_marker_fail_closed(self):
        for second, outcome in ((page(file(), marker='b'), 'duplicate_entry'),
                                (page(file('file2'), marker='a'), 'invalid_page'),
                                (page(marker='b'), 'invalid_page')):
            adapter = self.adapter(TOKEN, page(file(), marker='a'), second)
            with self.subTest(outcome=outcome), self.assertRaises(AliyunCatalogError) as error:
                adapter.catalog(LINK)
            self.assertEqual(error.exception.summary['outcome'], outcome)

    def test_missing_token_does_not_list(self):
        adapter = self.adapter({'share_token': 'header\r\ninjection'})
        with self.assertRaises(AliyunCatalogError) as error:
            adapter.catalog(LINK)
        self.assertEqual(error.exception.summary['outcome'], 'token_missing')
        self.assertEqual(adapter._post.call_count, 1)

    def test_preview_binds_to_share_and_file_and_ranks_trusted_hls(self):
        def row(url, height, status='finished'):
            return {'preview_url': url, 'template_height': height, 'status': status}
        low = 'https://cdn.aliyundrive.net/low.m3u8?sig=fixture'
        high = 'https://cdn.aliyundrive.net/high.m3u8?sig=fixture'
        preview = {'share_id': 'Test123', 'file_id': 'file1', 'video_preview_play_info': {
            'live_transcoding_task_list': [row(low, 720), row(high, 1080),
                                          row('https://cdn.aliyundrive.net.evil/a.m3u8', 2160),
                                          row('https://cdn.aliyundrive.net/pending.m3u8', 2160, 'running')]}}
        self.assertEqual(aliyun_preview_urls(preview, LINK, 'file1'), (high, low))
        with self.assertRaises(AliyunCatalogError) as error:
            aliyun_preview_urls(preview, LINK, 'file2')
        self.assertEqual(error.exception.summary['outcome'], 'selection_mismatch')

    def test_cancellation_precedes_http(self):
        adapter = AliyunShareCatalog(Mock(side_effect=InterruptedError))
        adapter.opener = Mock()
        with self.assertRaises(InterruptedError):
            adapter.catalog(LINK)
        adapter.opener.open.assert_not_called()


if __name__ == '__main__':
    unittest.main()
