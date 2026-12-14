import hashlib
import unittest
from unittest.mock import Mock

from audit_quark_copies import CopyAudit, TransferError


class CopyAuditTests(unittest.TestCase):
    def setUp(self):
        self.client = Mock()
        self.client.request.return_value = {'pdir_fid': 'folder'}
        self.original = {'pdir_fid': 'folder', 'fid': 'private'}
        self.client.children.return_value = [self.original]
        self.audit = CopyAudit(self.client)
        self.events = ['copy-audit task-registered', 'copy-audit new-copy digest=' + self.digest('fresh'),
                       'copy-audit target-matched', 'copy-audit cleanup-accepted']

    def digest(self, fid):
        return hashlib.sha256((self.audit.salt + fid).encode()).hexdigest()

    def test_exact_match_only(self):
        dll = Mock()
        dll.read_bytes.return_value = b'TVBOX_DIAG_QUARK_BASELINE'
        self.assertEqual(self.audit.worker_environment(dll)['TVBOX_DIAG_QUARK_BASELINE'],
                         self.audit.salt + self.digest('private'))
        report = self.audit.verify(self.events)
        self.assertTrue(report['verified'])
        self.assertNotIn('private', str(report))
        self.assertNotIn(self.digest('fresh'), str(report))
        for events in ([], self.events[:-1], self.events * 2, self.events + ['copy-audit blocked']):
            self.assertFalse(self.audit.verify(events)['verified'])
        self.events[1] = 'copy-audit new-copy digest=' + self.digest('private')
        self.assertFalse(self.audit.verify(self.events)['verified'])
        for args, kwargs in self.client.request.call_args_list:
            self.assertEqual(args[0], 'share/sharepage/dir')
            self.assertNotIn('data', kwargs)

    def test_same_count_different_files(self):
        self.client.children.return_value = [dict(self.original, fid='fresh')]
        report = self.audit.verify(self.events)
        self.assertFalse(report['verified'])
        self.assertEqual((report['missing'], report['added'], report['remaining']), (1, 1, 1))

    def test_invalid_snapshots(self):
        with self.assertRaises(TransferError):
            self.audit.worker_environment(Mock(read_bytes=lambda: b'old'))
        for rows in ([self.original] * 2, [dict(self.original, pdir_fid='elsewhere')],
                     [dict(self.original, fid=str(i+1)) for i in range(501)]):
            self.client.children.return_value = rows
            with self.assertRaises(TransferError):
                CopyAudit(self.client)
        self.client.request.return_value = {'pdir_fid': 'different'}
        with self.assertRaises(TransferError):
            self.audit.verify(self.events)
