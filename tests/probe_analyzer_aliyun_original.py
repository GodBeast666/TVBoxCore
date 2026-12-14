import io
import unittest
from email.message import Message
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

import analyze_source as analyzer
import source_aliyun_original as original
from source_aliyun_catalog import AliyunVideo
from source_aliyun_playback import AliyunPreviewSource
from source_inventory import Channel


LINK = 'https://www.alipan.com/s/Test123'
URL = 'https://cdn.aliyundrive.net/signed.mp4?a=1'


class ReadResponse(io.BytesIO):
    def __init__(self, content_range, data):
        super().__init__(data)
        self.status = 206
        self.headers = Message()
        self.headers['Content-Range'] = content_range
        self.headers['Content-Type'] = 'video/mp4'


class AliyunOriginalTests(unittest.TestCase):
    def workspace(self, entries):
        adapter = original.AliyunOriginal(Path('fixture'), lambda *_: None, lambda: None)
        adapter.drive, adapter.subject = 'drive1', 'owner1'
        adapter.request = Mock()
        adapter.register = Mock()
        directory = {'folder1': {'name': 'TVbox-Core', 'type': 'folder', 'drive_id': 'drive1', 'parent_file_id': 'root'}}
        adapter.list_files = Mock(side_effect=[directory, entries, {}])
        return adapter

    def test_unregistered_directory_and_unknown_entries_never_modified(self):
        claimed = {'folder': 'folder1', 'subject': 'owner1', 'drive': 'drive1', 'copy': 'old'}
        for record in (None, claimed, {**claimed, 'subject': 'wrong'}):
            adapter = self.workspace({'new': {'type': 'file'}})
            with patch.object(original.CloudCache, '_read_payload', return_value=record):
                with self.assertRaises(original.AliyunOriginalError):
                    adapter.workspace()
            adapter.request.assert_not_called()
            adapter.register.assert_not_called()

    def test_removes_only_registered_previous_copy(self):
        adapter = self.workspace({'old': {'type': 'file'}})
        record = {'folder': 'folder1', 'subject': 'owner1', 'drive': 'drive1', 'copy': 'old'}
        with patch.object(original.CloudCache, '_read_payload', return_value=record):
            self.assertEqual(adapter.workspace(), 'folder1')
        adapter.request.assert_called_once_with(original.TRASH, {'drive_id': 'drive1', 'file_id': 'old'})
        adapter.register.assert_called_once_with('folder1', None)

    def test_requires_exact_range_size_and_not_hls(self):
        block = b'\0\0\0\x20ftyp' + b'z' * 1016
        for first, second, should_pass in (
            (block, 'bytes 1536-2559/3072', True),
            (block, 'bytes 1536-2559/5000', False),
            (b'#EXTM3U' + b' ' * 1017, 'bytes 1536-2559/3072', False),
        ):
            transport = Mock()
            transport.open.side_effect = [ReadResponse('bytes 0-1023/3072', first), ReadResponse(second, block)]
            with patch.object(original, 'build_opener', return_value=transport):
                if should_pass:
                    original.verify_original(URL, {}, 3072, lambda: None)
                    self.assertEqual([call.args[0].get_header('Range') for call in transport.open.call_args_list],
                                     ['bytes=0-1023', 'bytes=1536-2559'])
                else:
                    with self.assertRaises(original.AliyunOriginalError):
                        original.verify_original(URL, {}, 3072, lambda: None)

    def test_original_requires_explicit_choice_and_never_falls_back_to_hls(self):
        video = AliyunVideo('file1', ('one.mp4',), 3072)
        with (patch.object(analyzer, 'AliyunShareCatalog') as catalog,
              patch.object(analyzer, 'AliyunOriginal') as transfer,
              patch.object(analyzer, 'aliyun_share_preview', return_value=AliyunPreviewSource(URL)) as preview):
            catalog.return_value.catalog.return_value = [video]
            transfer.return_value.original.side_effect = original.AliyunOriginalError('no URL')
            with self.assertRaisesRegex(original.AliyunOriginalError, 'no URL'):
                analyzer.resolve_aliyun_share(LINK, lambda rows: rows[0], None, lambda *_: None,
                                             lambda: None, allow_original=True)
            preview.assert_not_called()
            transfer.return_value.original.assert_called_once_with(LINK, video)
            analyzer.resolve_aliyun_share(LINK, lambda rows: rows[1], None, lambda *_: None,
                                         lambda: None, allow_original=True)
            preview.assert_called_once()

    def test_relay_is_a_secondary_route_only_after_verification(self):
        args = SimpleNamespace(native_only=True, reuse_cloud_cookies=False)
        handoff = original.AliyunOriginalSource(URL, {'Referer': 'https://www.alipan.com/'}, 3072)
        for outcomes, expected in [([None], 'direct'), ([original.AliyunOriginalError(), None], 'relay'),
                                   ([original.AliyunOriginalError(), original.AliyunOriginalError()], 'fail')]:
            with (patch.object(analyzer, 'analyze', return_value=handoff),
                  patch.object(analyzer, 'verify_original', side_effect=outcomes),
                  patch.object(analyzer, 'launch_potplayer') as launch):
                call = (Channel((), '', {}, ''), args, Path('mock.exe'), {}, lambda *_: None,
                        lambda *_: None, lambda: None)
                if expected == 'fail':
                    with self.assertRaises(original.AliyunOriginalError):
                        analyzer.run_playback(*call)
                    launch.assert_not_called()
                else:
                    relay = analyzer.run_playback(*call)
                    if expected == 'relay':
                        try:
                            self.assertIsNotNone(relay)
                            self.assertTrue(launch.call_args.args[1].startswith('http://127.0.0.1:'))
                        finally:
                            relay.close()
                    else:
                        self.assertIsNone(relay)
                        launch.assert_called_once_with(Path('mock.exe'), URL)
