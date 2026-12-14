import json
import tempfile
import unittest
from contextlib import nullcontext
from types import SimpleNamespace
from unittest.mock import Mock, patch

from analyze_source import analyze, resolve_guangya_share, resolve_reference_playback
from source_cloud_transfer import FOLDER, TransferError
from source_guangya_transfer import GuangyaTransfer, guangya_episode, guangya_share_link
from source_cancellation import AnalysisCancelled
from source_playback import Episode


SOURCE = {'fileId': 'shared', 'fileName': 'fixture.mp4', 'resType': 1, 'gcid': 'content'}
COPY = {**SOURCE, 'fileId': 'copy', 'parentId': 'folder'}
FOLDER_ROW = {'fileId': 'folder', 'fileName': FOLDER, 'resType': 2}
ITEM = {'share': 'share', 'fid': 'shared', 'name': 'fixture.mp4', 'code': 'pw01'}


class GuangyaTransferTests(unittest.TestCase):
    def setUp(self):
        directory = self.enterContext(tempfile.TemporaryDirectory())
        self.transfer = GuangyaTransfer(directory, Mock(), Mock())
        self.transfer.session = {'access_token': 'test-access', 'subject': 'account'}
        self.transfer.request = Mock()

    def test_channel_and_search_dispatch_to_same_transfer(self):
        url = 'https://www.guangyapan.com/s/share?code=pw01'
        self.assertIsNone(guangya_episode(Episode('光鸭', 'fixture', 'https://example.test/s/share')))
        media = ('https://example.test/video.mp4', {'Referer': 'https://www.guangyapan.com/'})
        callback = Mock(return_value=media)
        transfers = ((guangya_episode, callback),)
        row = {'vod_play_from': '光鸭云盘', 'vod_play_url': 'fixture$' + url}
        result = resolve_reference_playback(None, '', (row, lambda items: items[0]), Mock(), Mock(), transfers=transfers)
        self.assertEqual(result, media)
        callback.assert_called_once_with({**ITEM, 'fid': None, 'name': 'fixture'})
        desc = json.dumps({'flag': 'guangya', 'shareId': 'share', 'fileId': 'shared',
                           'fileName': 'fixture.mp4', 'code': 'pw01'})
        probe = Mock()
        probe.call.return_value = ({'状态': 'JSON'}, {'list': [{**row, 'vod_play_url': 'fixture$' + desc}]})
        result = resolve_reference_playback(probe, '', ({'vod_id': '1'}, lambda items: items[0]), Mock(), Mock(), transfers=transfers)
        self.assertEqual(result, media)
        callback.assert_called_with(ITEM)
        probe.call.assert_called_once_with('detailContent', ['', '1'])

    def test_empty_cloud_directory_response_can_be_an_empty_object(self):
        self.transfer.request.return_value = {}
        self.assertEqual(list(self.transfer.files('folder')), [])

    def test_unregistered_root_and_unknown_children_are_never_modified(self):
        self.transfer.files = Mock(return_value=[FOLDER_ROW])
        with self.assertRaises(TransferError):
            self.transfer.workspace()
        self.transfer.files.return_value = [COPY]
        with self.assertRaises(TransferError):
            self.transfer.clean('folder', {'some-other-file'})
        self.transfer.request.assert_not_called()

    def test_transfer_checks_destination_before_requesting_preview(self):
        transfer = self.transfer
        transfer.request.side_effect = [{'accessToken': 'share-token'}, {'taskId': 'task'},
                                        {'fileInfo': COPY}, {'signedURL': 'https://example.test/video.mp4'}]
        transfer.selected_file = Mock(return_value=SOURCE)
        transfer.workspace = Mock(return_value=('folder', {'old'}))
        transfer.clean = Mock()
        transfer.files = Mock(return_value=[COPY])
        transfer.wait_task = Mock()
        transfer.register = Mock()
        self.assertEqual(transfer._transfer(ITEM)[0], 'https://example.test/video.mp4')
        transfer.clean.assert_called_once_with('folder', {'old'})
        transfer.wait_task.assert_called_once_with('task', '转存分享')
        transfer.register.assert_called_once_with('folder', ['copy'])
        self.assertEqual(transfer.request.call_args_list[1].args[2],
                         {'fileIds': ['shared'], 'parentId': 'folder', 'accessToken': 'share-token',
                          'shareCode': 'pw01'})
        self.assertEqual(transfer.request.call_args.args[2], {'fileId': 'copy', 'gcid': 'content'})

    def test_wrong_account_folder_is_not_reused(self):
        self.transfer.files = Mock(return_value=[FOLDER_ROW])
        record = {'folder': 'folder', 'subject': 'different-account', 'copies': ['copy']}
        with patch('source_guangya_transfer.CloudCache._read_payload', return_value=record):
            with self.assertRaises(TransferError):
                self.transfer.workspace()
        self.transfer.request.assert_not_called()


    def test_share_links_are_restricted_and_ambiguous_codes_are_rejected(self):
        url = 'https://www.guangyapan.com/s/share?code=pw01'
        self.assertEqual(guangya_share_link(url), {'share': 'share', 'code': 'pw01'})
        for value in (url.replace('guangyapan.com', 'guangyapan.com.example.test'),
                      url.replace('https:', 'http:'), url + '&code=other', url + '#fragment',
                      url.replace('/s/', '/file/')):
            self.assertIsNone(guangya_share_link(value))

    def test_listing_walks_share_subfolders_without_modifying_workspace(self):
        transfer = self.transfer
        transfer.account = Mock(return_value=nullcontext())
        transfer.request.return_value = {'accessToken': 'share-token'}
        transfer.files = Mock(side_effect=[[FOLDER_ROW], [SOURCE]])
        transfer.workspace = Mock()
        link = {'share': 'share', 'code': 'pw01'}
        listed = transfer.list_shared_videos(link)
        self.assertEqual(listed, [(FOLDER + ' / fixture.mp4', ITEM)])
        self.assertEqual([c.args[0] for c in transfer.files.call_args_list], ['', 'folder'])
        transfer.workspace.assert_not_called()
        self.assertEqual([c.args[0] for c in transfer.request.call_args_list], ['get_share_access_token'])

    def test_multiple_files_are_selected_by_id_and_cancel_never_transfers(self):
        adapter = Mock()
        adapter.list_shared_videos.return_value = [('同名.mp4', ITEM), ('同名.mp4', {**ITEM, 'fid': 'other'})]
        link = {'share': 'share', 'code': 'pw01'}
        self.assertIs(resolve_guangya_share(link, lambda choices: choices[1], adapter, Mock()),
                      adapter.transfer.return_value)
        adapter.transfer.assert_called_once_with({**ITEM, 'fid': 'other'})
        adapter.transfer.reset_mock()

        def cancel(_):
            raise AnalysisCancelled

        with self.assertRaises(AnalysisCancelled):
            resolve_guangya_share(link, cancel, adapter, Mock())
        adapter.transfer.assert_not_called()

    def test_raw_share_uses_adapter_before_loading_spider(self):
        channel = SimpleNamespace(direct_kind='', kind='JAR/DEX', vip_flags=[])
        args = SimpleNamespace(native_only=False, jvm_only=False, reuse_cloud_cookies=True,
                               cloud_cache_dir=None, allow_cloud_transfers=True)
        item = {'vod_id': 'https://www.guangyapan.com/s/share',
                'vod_url': 'https://www.guangyapan.com/s/share?code=pw01'}
        with patch('analyze_source.GuangyaTransfer') as adapter, patch('analyze_source.prepare_jar') as prepare:
            adapter.return_value.list_shared_videos.return_value = [('fixture.mp4', ITEM)]
            result = analyze(channel, args, None, {'阶段': []}, Mock(), Mock(),
                             playback=(item, lambda choices: choices[0]))
        self.assertIs(result, adapter.return_value.transfer.return_value)
        adapter.return_value.list_shared_videos.assert_called_once_with(
            {'share': 'share', 'code': 'pw01', 'fid': None})
        adapter.return_value.transfer.assert_called_once_with(ITEM)
        prepare.assert_not_called()


if __name__ == '__main__':
    unittest.main()
