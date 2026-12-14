import tempfile
import unittest
from unittest.mock import Mock

from audit_analyzer_playback import IsolatedQuarkTransfer, ProviderLineMissing, choose_audit_episode, ranked_samples
from source_cloud_transfer import FOLDER, TransferError
from source_playback import Episode


class CloudAuditTests(unittest.TestCase):
    def test_ranked_samples_keeps_date_rows_and_diversifies_named_items(self):
        date = ({'vod_name': '2026-12-06', 'vod_play_url': 'episode$id'}, 'basketball')
        match = ({'vod_name': 'Team A vs Team B'}, 'football')
        second = ({'vod_name': 'Another match'}, 'football')
        dated_match = ({'vod_name': '2026-12-06 Team C vs Team D'}, 'basketball')
        self.assertEqual(ranked_samples([date, match, second, dated_match]),
                         [match, dated_match, second, date])
        self.assertEqual(ranked_samples([date]), [date])

    def test_filters_by_provider_before_picking_a_line(self):
        episodes = [Episode('HD5播放', '01', 'a'), Episode('优汐智', '01', 'b'),
                    Episode('夸父原1', '01', 'c'), Episode('夸父智2', '01', 'd')]
        row = {}
        self.assertEqual(choose_audit_episode(episodes, 1, None, row, provider='quark'), episodes[3])
        self.assertEqual((row['line'], row['line_count']), ('夸父智2', 2))
        for offset, provider in ((2, 'quark'), (0, 'guangya')):
            with self.assertRaises(ProviderLineMissing):
                choose_audit_episode(episodes, offset, None, {}, provider=provider)

    def test_baidu_share_fallback_is_a_baidu_line(self):
        episode = Episode('百度分享', '01', 'a')
        self.assertEqual(choose_audit_episode([episode], 0, None, {}, provider='baidu'), episode)

    def test_isolation_recycles_only_its_new_folder_with_confirmed_copy(self):
        with tempfile.TemporaryDirectory() as tmp:
            progress = Mock()
            client = IsolatedQuarkTransfer(tmp, progress, Mock())
            self.assertNotEqual(client.name, FOLDER)
            managed = {'fid': 'production', 'pdir_fid': '0', 'dir': True, 'file_name': FOLDER}
            own = {'fid': 'test-folder', 'pdir_fid': '0', 'dir': True, 'file_name': client.name}
            client.request = Mock(side_effect=[{'fid': 'test-folder'}, {'task_id': 'recycle'}])
            client.list_files = Mock(side_effect=[[managed, own], [managed, own], [managed, own], [managed]])
            client.children = Mock(return_value=[])
            client.wait_task = Mock()
            folder = client.workspace()
            client.clean(folder)
            with self.assertRaises(TransferError):
                client.clean('production')
            client.children.return_value = [{'fid': 'test-copy', 'dir': False, 'pdir_fid': folder}]
            client.close()
            self.assertEqual(client.request.call_count, 1)
            progress.assert_called_with('audit_cleanup', 'retained_unverified')
            client.copy_id = 'test-copy'
            client.close()
            self.assertEqual(client.request.call_args.kwargs['data']['filelist'], ['test-folder'])
            client.wait_task.assert_called_once_with('recycle', '回收临时测试目录')
            progress.assert_called_with('audit_cleanup', 'recycled')
