"""Read-only directory checks for an isolated native playerContent test worker."""

import hashlib
import re
import secrets

from source_cloud_transfer import TransferError, valid_id


class CopyAudit:
    """One snapshot per worker. The DLL owns the per-call checks and the JAR owns cleanup."""

    def __init__(self, client):
        self.client = client
        self.salt = secrets.token_hex(16)
        self.folder = self._folder()
        self.before = self._snapshot()
        # The Windows environment value is limited to 32767 characters.
        if len(self.before) > 500:
            raise TransferError('夸克转存目录过大，未启动本次测试。')

    def _folder(self):
        folder = self.client.request('share/sharepage/dir', '核对默认转存目录', query={'aver': '1'}).get('pdir_fid')
        if not valid_id(folder) or folder == '0':
            raise TransferError('无法确定默认转存目录。')
        return folder

    def _snapshot(self):
        result = set()
        for row in self.client.children(self.folder):
            fid = row.get('fid')
            if not valid_id(fid) or fid == '0' or row.get('pdir_fid') != self.folder:
                raise TransferError('转存目录内容不一致。')
            digest = hashlib.sha256((self.salt + fid).encode()).hexdigest()
            if digest in result:
                raise TransferError('转存目录返回了重复记录。')
            result.add(digest)
        return result

    def worker_environment(self, dll):
        if b'TVBOX_DIAG_QUARK_BASELINE' not in dll.read_bytes():
            raise TransferError('此 DLL 未包含临时副本核对功能。')
        return {'TVBOX_DIAG_QUARK_BASELINE': self.salt + ''.join(sorted(self.before))}

    def verify(self, lines):
        """Read after worker shutdown, even on playback failure. Return counts only."""
        if self._folder() != self.folder:
            raise TransferError('默认转存目录变化，未确认清理结果。')
        after = self._snapshot()
        copies = set()
        events = []
        for line in lines:
            if 'copy-audit ' not in line:
                continue
            event = line.partition('copy-audit ')[2].strip()
            match = re.fullmatch(r'new-copy digest=([0-9a-f]{64})', event)
            if match:
                copies.add(match[1])
                event = 'new-copy'
            events.append(event)
        expected = ['task-registered', 'new-copy', 'target-matched', 'cleanup-accepted']
        matched = bool(copies) and events == expected * len(copies) and not copies.intersection(self.before)
        return dict(verified=matched and after == self.before, tasks=events.count('task-registered'),
                    copies=len(copies), accepted=events.count('cleanup-accepted'),
                    remaining=len(copies & after), added=len(after - self.before), missing=len(self.before - after))
