"""Guangya share restore and playback using the account's device session."""

import json
import time
from collections import deque
from contextlib import contextmanager
from types import SimpleNamespace
from urllib.parse import parse_qs, urlsplit

from source_cloud_login import CloudCache, DeviceLogin, device_request, line_provider_matches
from source_cloud_transfer import FOLDER, MEDIA, TransferError, transfer_lock, valid_id
from source_playback import stream_url


PROVIDER = 'guangya'
ORIGIN = 'https://www.guangyapan.com/'
BASE = 'https://api.guangyapan.com/userres/v1/'


def media_name(name):
    return isinstance(name, str) and 1 <= len(name) <= 512 and name.lower().endswith(MEDIA)


def guangya_episode(episode):
    value = episode.id
    if len(value) > 16384:
        return None
    try:
        if value.startswith('{'):
            data = json.loads(value)
            if not isinstance(data, dict):
                return None
            if not line_provider_matches(PROVIDER, episode.line, data.get('flag')):
                return None
            share, fid, name = (data.get(key) for key in ('shareId', 'fileId', 'fileName'))
            code = data.get('code', '')
            if valid_id(share) and valid_id(fid) and media_name(name) and (code == '' or valid_id(code)):
                return {'share': share, 'fid': fid, 'name': name, 'code': code}
            return None
        link = guangya_share_link(value)
        return {**link, 'fid': None, 'name': episode.name} if link else None
    except (ValueError, RecursionError):
        return None


def guangya_share_link(value):
    if not isinstance(value, str) or len(value) > 4096 or any(ord(c) <= 32 or ord(c) == 127 for c in value):
        return None
    try:
        parts = urlsplit(value)
        if (parts.scheme != 'https' or parts.fragment or
                parts.netloc not in ('www.guangyapan.com', 'app.guangyapan.com', 'guangyapan.com')):
            return None
        path = parts.path.strip('/').split('/')
        if len(path) != 2 or path[0] != 's' or not valid_id(path[1]):
            return None
        codes = parse_qs(parts.query, keep_blank_values=True, max_num_fields=20).get('code', [''])
        if len(codes) == 1 and (not codes[0] or valid_id(codes[0])):
            return {'share': path[1], 'code': codes[0]}
    except ValueError:
        pass
    return None


class GuangyaTransfer:
    def __init__(self, directory, progress, check_cancel):
        self.cache = CloudCache(directory)
        self.marker = self.cache.directory / 'guangya.transfer.dpapi'
        self.progress = progress
        self.check_cancel = check_cancel

    @contextmanager
    def account(self):
        try:
            from playwright.sync_api import sync_playwright
        except ImportError:
            raise TransferError('光鸭播放需安装分析工具的 Playwright 依赖。') from None
        self.session = self.cache.load_session(PROVIDER)
        if not self.session:
            raise TransferError('光鸭没有可复用的登录缓存，请先扫码。')
        with sync_playwright() as playwright:
            self.send = lambda *args, **kwargs: device_request(playwright, *args, **kwargs)
            self.progress('phase', '恢复光鸭缓存并验证账号')
            verified, session = DeviceLogin(PROVIDER, self.send).restore(
                self.session, SimpleNamespace(is_set=self._check_active))
            self.check_cancel()
            if verified is not True:
                reason = '会话失效，请重新扫码' if verified is False else '账号验证暂不可用'
                raise TransferError(f'光鸭{reason}。')
            if session != self.session:
                self.cache.save_device(PROVIDER, session)
                self.session = session
            yield

    def transfer(self, item):
        with transfer_lock(self.cache, PROVIDER), self.account():
            return self._transfer(item)

    def share_token(self, item):
        token = self.request('get_share_access_token', '打开分享',
                             {'shareId': item['share'], 'code': item['code']}).get('accessToken')
        if not isinstance(token, str) or not 1 <= len(token) <= 4096:
            raise TransferError('光鸭没有返回可用的分享授权。')
        return token

    def list_shared_videos(self, item):
        """Enumerate a bounded tree without touching the transfer directory."""
        with self.account():
            self.progress('phase', '读取光鸭分享中的视频')
            token = self.share_token(item)
            folders = deque([('', ())])
            seen = set()
            videos = []
            while folders:
                self.check_cancel()
                parent, path = folders.popleft()
                for row in self.files(parent, share_token=token):
                    fid = row['fileId']
                    if fid in seen:
                        raise TransferError('光鸭分享中的文件 ID 重复。')
                    seen.add(fid)
                    name = row.get('fileName')
                    if not isinstance(name, str) or not 1 <= len(name) <= 512 or any(ord(c) < 32 for c in name):
                        continue
                    if row.get('resType') == 2:
                        if len(path) >= 3 or len(folders) >= 16 or len(seen) >= 1000:
                            raise TransferError('光鸭分享目录过大，请使用明确选集的线路。')
                        folders.append((fid, (*path, name)))
                    elif row.get('resType') == 1 and media_name(name):
                        videos.append((' / '.join((*path, name)),
                                       {'share': item['share'], 'code': item['code'], 'fid': fid, 'name': name}))
                    if len(seen) >= 1000 or len(videos) >= 200:
                        raise TransferError('光鸭分享目录过大，请使用明确选集的线路。')
            return videos

    def _check_active(self):
        self.check_cancel()
        return False

    def request(self, path, stage, body):
        self.check_cancel()
        status, result = self.send('POST', BASE + path, PROVIDER, body=body,
                                   bearer=self.session['access_token'])
        self.check_cancel()
        code = result.get('code', 0)
        if status != 200 or type(code) is not int or code != 0:
            reason = f'HTTP {status}' if status and status != 200 else (
                f'服务代码 {code}' if type(code) is int and code else '请求失败或超时')
            raise TransferError(f'光鸭{stage}：{reason}。')
        data = result.get('data')
        if isinstance(data, dict):
            return data
        raise TransferError(f'光鸭{stage}：缺少数据。')

    def files(self, parent, *, share_token=None):
        seen = set()
        for page in range(20):
            args = {'parentId': parent, 'page': page, 'pageSize': 50}
            path = 'file/get_file_list'
            if share_token is not None:
                args['accessToken'] = share_token
                path = 'get_share_page_files_list'
            payload = self.request(path, '读取文件列表', args)
            entries = payload.get('list')
            if page == 0 and entries is None and (not payload or payload.get('total') == 0):
                return
            if not isinstance(entries, list) or len(entries) > 50:
                break
            for entry in entries:
                fid = entry.get('fileId') if isinstance(entry, dict) else None
                if not valid_id(fid) or fid in seen:
                    raise TransferError('光鸭文件列表中的 ID 不一致。')
                seen.add(fid)
                yield entry
            total = payload.get('total')
            if type(total) is int:
                if len(seen) == total:
                    return
                if len(seen) > total or not entries:
                    break
            elif len(entries) < 50:
                return
        raise TransferError('光鸭文件列表不完整，未执行修改。')

    def selected_file(self, item, token):
        if item['fid']:
            payload = self.request('get_share_file_detail', '核对分享文件',
                                   {'accessToken': token, 'fileId': item['fid']})
            row = payload.get('fileInfo', payload)
            if (isinstance(row, dict) and row.get('fileId') == item['fid']
                    and row.get('fileName') == item['name'] and row.get('resType') == 1):
                return row
            raise TransferError('光鸭分享没有返回与选集一致的文件。')
        root = list(self.files('', share_token=token))
        media = [row for row in root if row.get('resType') == 1 and media_name(row.get('fileName'))]
        exact = [row for row in media if row['fileName'] == item['name']
                 or row['fileName'].rsplit('.', 1)[0] == item['name']]
        if len(exact) == 1:
            return exact[0]
        if len(root) == 1 and len(media) == 1:
            return media[0]
        raise TransferError('光鸭分享不能唯一定位选集，请使用包含文件 ID 的播放线路。')

    def register(self, folder, copies):
        record = {'v': 1, 'provider': PROVIDER, 'subject': self.session['subject'],
                  'folder': folder, 'copies': copies}
        CloudCache._write(self.marker, record, lambda path: CloudCache._read_payload(PROVIDER, path) == record)
        return record

    def workspace(self):
        record = CloudCache._read_payload(PROVIDER, self.marker)
        rows = [row for row in self.files('') if row.get('fileName') == FOLDER]
        if not rows:
            created = self.request('file/create_dir', '创建转存目录',
                                   {'parentId': '', 'dirName': FOLDER, 'failIfNameExist': True}).get('fileId')
            if not valid_id(created):
                raise TransferError('光鸭没有返回可登记的转存目录 ID。')
            record = self.register(created, [])
            rows = [row for row in self.files('') if row.get('fileName') == FOLDER]
        if (not record or record.get('subject') != self.session['subject'] or len(rows) != 1
                or rows[0]['fileId'] != record.get('folder') or rows[0].get('resType') != 2
                or rows[0].get('parentId') not in (None, '') or not isinstance(record.get('copies'), list)
                or not all(valid_id(fid) for fid in record['copies'])):
            raise TransferError('光鸭 TVbox-Core 不是当前账号已登记的根目录，未清理。')
        return record['folder'], set(record['copies'])

    def wait_task(self, task, stage):
        if not valid_id(task):
            raise TransferError(f'光鸭{stage}缺少任务 ID。')
        for _ in range(25):
            reply = self.request('get_task_status', stage, {'taskId': task})
            state, detail = reply.get('status'), reply.get('detail')
            if state == 2 and not (isinstance(detail, dict) and detail.get('code')):
                return
            if state not in (0, 1):
                raise TransferError(f'光鸭{stage}失败。')
            time.sleep(1)
        raise TransferError(f'光鸭{stage}等待超时。')

    def clean(self, folder, recorded):
        children = list(self.files(folder))
        if any(row.get('resType') != 1 or row.get('parentId') not in (folder, None)
               or row['fileId'] not in recorded for row in children):
            raise TransferError('光鸭转存目录包含未登记的文件或子目录，未清理。')
        if children:
            task = self.request('file/delete_file', '清理转存目录',
                                {'fileIds': [row['fileId'] for row in children]}).get('taskId')
            self.wait_task(task, '清理转存目录')
            if list(self.files(folder)):
                raise TransferError('光鸭转存目录仍有旧文件，未提交转存。')

    def preview(self, row):
        fid = row['fileId']
        detail = self.request('file/get_file_detail', '核对转存文件', {'fileId': fid})
        info = detail.get('fileInfo')
        if not isinstance(info, dict) or info.get('fileId') != fid or not valid_id(info.get('gcid')):
            raise TransferError('光鸭未返回转存文件的媒体 ID。')
        result = self.request('file/get_vod_download_url', '读取转存文件的预览地址',
                              {'fileId': fid, 'gcid': info['gcid']})
        url = result.get('signedURL')
        parsed = stream_url(url)
        if parsed.scheme != 'https' or parsed.port not in (None, 443):
            raise TransferError('光鸭返回的预览地址不受支持。')
        return url, {'Referer': ORIGIN}

    def _transfer(self, item):
        self.progress('phase', '核对光鸭分享与选集')
        token = self.share_token(item)
        chosen = self.selected_file(item, token)
        self.progress('phase', '核对并清理光鸭 TVbox-Core')
        folder, registered = self.workspace()
        self.clean(folder, registered)
        self.progress('phase', '转存光鸭片源到 TVbox-Core')
        body = {'accessToken': token, 'fileIds': [chosen['fileId']], 'parentId': folder}
        if item['code']:
            body['shareCode'] = item['code']
        task = self.request('restore_share', '提交分享转存', body).get('taskId')
        self.wait_task(task, '转存分享')
        copies = list(self.files(folder))
        if (len(copies) != 1 or copies[0].get('resType') != 1 or copies[0]['fileId'] == chosen['fileId']
                or copies[0].get('fileName') != chosen['fileName'] or copies[0].get('parentId') not in (None, folder)
                or (chosen.get('gcid') and copies[0].get('gcid') != chosen['gcid'])):
            raise TransferError('光鸭转存目录未返回与选集一致的新文件。')
        self.register(folder, [copies[0]['fileId']])
        self.progress('phase', '读取光鸭已转存的媒体文件')
        return self.preview(copies[0])
