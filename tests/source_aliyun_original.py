"""Managed Aliyun share transfer and exact original-file Range verification."""

import re
from contextlib import contextmanager
from http.client import HTTPException
from json import JSONDecodeError
from urllib.error import HTTPError
from urllib.request import ProxyHandler, Request, build_opener
from urllib.parse import urlsplit

from source_aliyun_catalog import API, ID, TOKEN_PATH, AliyunShareCatalog, aliyun_cdn_url, aliyun_share_link
from source_cloud_login import ALIYUN_DRIVE, ALIYUN_ORIGIN, ALIYUN_USER_HOSTS, CloudCache
from source_cloud_transfer import FOLDER, NoRedirect, transfer_lock
from source_playback import media_prefix

LIST = '/adrive/v3/file/list'
CREATE = '/v2/file/create'
COPY = '/adrive/v2/batch'
TRASH = '/v2/recyclebin/trash'
GET = '/v2/file/get'
DOWNLOAD = '/v2/file/get_download_url'


def aliyun_original_url(url):
    if aliyun_cdn_url(url):
        return True
    if (not isinstance(url, str) or not 1 <= len(url) <= 8192
            or any(ord(char) <= 32 or ord(char) == 127 for char in url)):
        return False
    try:
        parts = urlsplit(url)
        host = parts.hostname or ''
        return (parts.scheme == 'https' and parts.port in (None, 443) and parts.username is None
                and not parts.fragment and bool(re.fullmatch(
                    r'(?:(?:[a-z0-9-]+\.)*data\.(?:alicloudccp\.com|aliyunpds\.com)|'
                    r'(?:[a-z0-9-]+\.)+aliyundrive\.cloud)', host)))
    except ValueError:
        return False


def valid_id(value):
    return isinstance(value, str) and ID.fullmatch(value) is not None


class AliyunOriginalError(ValueError):
    pass


class AliyunOriginalSource(tuple):
    def __new__(cls, url, headers, size):
        result = super().__new__(cls, (url, headers))
        result.size = size
        return result


@contextmanager
def aliyun_account(cache, check_cancel):
    try:
        from playwright.sync_api import Error, sync_playwright
    except ImportError:
        raise AliyunOriginalError('阿里云盘原画需要安装分析工具的 Playwright 依赖。') from None
    session = cache.load_aliyun()
    if not session:
        raise AliyunOriginalError('没有可复用的阿里云盘登录缓存。')
    storage = {'cookies': [], 'origins': [{'origin': ALIYUN_ORIGIN,
               'localStorage': [{'name': k, 'value': v} for k, v in session.items()]}]}
    try:
        with sync_playwright() as pw:
            browser = None
            for channel in ('msedge', 'chrome', None):
                check_cancel()
                try:
                    browser = pw.chromium.launch(channel=channel, headless=True, timeout=8000)
                    break
                except Error:
                    continue
            if browser is None:
                raise AliyunOriginalError('无法启动阿里云盘后台登录环境。')
            try:
                context = browser.new_context(storage_state=storage)
                page = context.new_page()

                def account_reply(response):
                    parts = urlsplit(response.url)
                    return (response.ok and parts.scheme == 'https' and parts.netloc in ALIYUN_USER_HOSTS
                            and parts.path == '/v2/user/get')

                with page.expect_response(account_reply, timeout=15000) as event:
                    page.goto(ALIYUN_DRIVE, wait_until='commit', timeout=10500)
                response = event.value
                check_cancel()
                account = response.json()
                if not isinstance(account, dict):
                    raise AliyunOriginalError('阿里云盘未返回有效的登录账号。')
                subject = account.get('user_id')
                drive = account.get('resource_drive_id') or account.get('default_drive_id')
                observed = response.request.all_headers()
                headers = {name: observed[name] for name in ('authorization', 'x-device-id', 'x-signature',
                           'x-canary', 'user-agent') if observed.get(name)}
                headers.update({'origin': ALIYUN_ORIGIN, 'referer': ALIYUN_ORIGIN + '/'})
                if not valid_id(subject) or not valid_id(drive) or 'authorization' not in headers:
                    raise AliyunOriginalError('阿里云盘未返回有效的账号或资源盘。')

                def request(path, body, token=None):
                    if path not in (LIST, CREATE, COPY, TRASH, GET, DOWNLOAD):
                        raise ValueError('unsupported Aliyun account endpoint')
                    check_cancel()
                    outgoing = {**headers, **({'x-share-token': token} if token else {})}
                    reply = context.request.post(API + path, data=body, headers=outgoing,
                                                 timeout=9000, max_redirects=0)
                    try:
                        if not reply.ok:
                            raise AliyunOriginalError(f'阿里云盘 {path} 返回 HTTP {reply.status}。')
                        result = {} if path == TRASH and reply.status == 204 else reply.json()
                    finally:
                        reply.dispose()
                    if not isinstance(result, dict) or result.get('code'):
                        raise AliyunOriginalError(f'阿里云盘 {path} 未确认成功。')
                    return result

                yield request, subject, drive
            finally:
                browser.close()
    except (Error, UnicodeError, JSONDecodeError):
        raise AliyunOriginalError('阿里云盘后台登录或账户请求失败。') from None


def verify_original(url, headers, size, check_cancel, *, scoped=True):
    if (scoped and not aliyun_original_url(url)) or type(size) is not int or size < 1024:
        raise AliyunOriginalError('阿里云盘原文件地址或大小无效。')
    transport = build_opener(ProxyHandler({}), NoRedirect())
    for offset in (0, size // 2):
        check_cancel()
        length = min(1024, size - offset)
        end = offset + length - 1
        request = Request(url, headers={**headers, 'Range': f'bytes={offset}-{end}', 'Accept-Encoding': 'identity'})
        try:
            with transport.open(request, timeout=8) as response:
                mime = response.headers.get_content_type()
                if (response.status != 206 or response.headers.get('Content-Range') != f'bytes {offset}-{end}/{size}'
                        or response.headers.get('Content-Encoding', 'identity').lower() != 'identity'
                        or not (mime.startswith('video/') or mime in ('application/octet-stream', 'application/oct-stream', 'binary/octet-stream'))):
                    raise AliyunOriginalError('阿里云盘没有返回与原文件匹配的 Range 数据。')
                data = response.read(length + 1)
                if len(data) != length or (offset == 0 and (not media_prefix(data)
                        or data.removeprefix(b'\xef\xbb\xbf').startswith(b'#EXTM3U'))):
                    raise AliyunOriginalError('阿里云盘原文件读取不完整或不是已识别的媒体格式。')
        except HTTPError as error:
            error.close()
            raise AliyunOriginalError(f'阿里云盘原文件 Range 请求返回 HTTP {error.code}。') from None
        except (OSError, HTTPException):
            raise AliyunOriginalError('阿里云盘原文件 Range 请求失败。') from None
    check_cancel()


class AliyunOriginal:
    def __init__(self, cache_dir, progress, check_cancel):
        self.cache = CloudCache(cache_dir)
        self.marker = self.cache.directory / 'aliyun.transfer.dpapi'
        self.progress, self.check_cancel = progress, check_cancel

    def list_files(self, parent):
        marker, cursors, rows = '', set(), {}
        for _ in range(40):
            payload = {'drive_id': self.drive, 'parent_file_id': parent, 'limit': 100}
            if marker:
                payload['marker'] = marker
            result = self.request(LIST, payload)
            entries, marker = result.get('items'), result.get('next_marker')
            if (not isinstance(entries, list) or len(entries) > 100 or not isinstance(marker, str)
                    or len(marker) > 4096 or (marker and (marker in cursors or not entries))):
                break
            for row in entries:
                fid = row.get('file_id') if isinstance(row, dict) else None
                if not valid_id(fid) or fid in rows:
                    raise AliyunOriginalError('阿里云盘文件列表 ID 无效或重复。')
                rows[fid] = row
            if not marker:
                return rows
            cursors.add(marker)
        raise AliyunOriginalError('阿里云盘文件列表不完整，已停止操作。')

    def register(self, folder, file_id):
        record = {'v': 1, 'provider': 'aliyun', 'subject': self.subject, 'drive': self.drive,
                  'folder': folder, 'copy': file_id}
        CloudCache._write(self.marker, record, lambda path: CloudCache._read_payload('aliyun', path) == record)

    def workspace(self):
        root = self.list_files('root')
        named = [fid for fid, row in root.items() if str(row.get('name', '')).casefold() == FOLDER.casefold()]
        record = CloudCache._read_payload('aliyun', self.marker)
        if record is None:
            if named:
                raise AliyunOriginalError('已有未登记的阿里云盘 TVbox-Core，未清理或写入。')
            self.check_cancel()
            created = self.request(CREATE, {'drive_id': self.drive, 'parent_file_id': 'root', 'name': FOLDER,
                                            'type': 'folder', 'check_name_mode': 'refuse'})
            folder = created.get('file_id')
            if created.get('exist') is True or not valid_id(folder):
                raise AliyunOriginalError('阿里云盘未确认新建 TVbox-Core，未接管该目录。')
            root = self.list_files('root')
            row = root.get(folder, {})
            matches = [fid for fid, entry in root.items() if str(entry.get('name', '')).casefold() == FOLDER.casefold()]
            if (matches != [folder] or row.get('type') != 'folder' or row.get('name') != FOLDER
                    or row.get('parent_file_id') != 'root' or row.get('drive_id') != self.drive
                    or self.list_files(folder)):
                raise AliyunOriginalError('阿里云盘未确认新建空的 TVbox-Core，未接管该目录。')
            self.register(folder, None)
            return folder
        folder, file_id = record.get('folder'), record.get('copy')
        row = root.get(folder, {}) if valid_id(folder) else {}
        if (record.get('subject') != self.subject or record.get('drive') != self.drive or named != [folder]
                or row.get('type') != 'folder' or row.get('name') != FOLDER
                or row.get('parent_file_id') != 'root' or row.get('drive_id') != self.drive
                or (file_id is not None and not valid_id(file_id))):
            raise AliyunOriginalError('阿里云盘 TVbox-Core 归属未通过验证，未清理或写入。')
        contents = self.list_files(folder)
        if any(fid != file_id or row.get('type') != 'file' for fid, row in contents.items()):
            raise AliyunOriginalError('阿里云盘 TVbox-Core 含有未登记的内容，未清理或写入。')
        if file_id in contents:
            self.request(TRASH, {'drive_id': self.drive, 'file_id': file_id})
            if self.list_files(folder):
                raise AliyunOriginalError('阿里云盘旧转存未确认移入回收站。')
        self.register(folder, None)
        return folder

    def original(self, link, video):
        share = aliyun_share_link(link)
        if not share or not valid_id(video.file_id) or type(video.size) is not int or video.size < 1024:
            raise AliyunOriginalError('缺少精确的阿里云盘选集 ID 或原文件大小。')
        share_id, _, password = share
        catalog = AliyunShareCatalog(self.check_cancel)
        token = catalog._post(TOKEN_PATH, {'share_id': share_id, 'share_pwd': password}).get('share_token')
        if not isinstance(token, str) or not re.fullmatch(r'[!-~]{1,4096}', token):
            raise AliyunOriginalError('阿里云盘未返回可用的分享会话。')
        from source_aliyun_open import AliyunOpen

        open_platform = AliyunOpen(self.cache.directory, self.check_cancel)
        with transfer_lock(self.cache, 'aliyun'), aliyun_account(self.cache, self.check_cancel) as auth:
            self.request, self.subject, self.drive = auth
            signer = open_platform.ready(self.subject, self.drive) if open_platform.path.is_file() else None
            self.progress('phase', '核对并清理阿里云盘 TVbox-Core')
            folder = self.workspace()
            if self.list_files(folder):
                raise AliyunOriginalError('阿里云盘转存目录非空，已停止转存。')
            self.progress('phase', '转存选定原文件到阿里云盘 TVbox-Core')
            body = {'file_id': video.file_id, 'share_id': share_id,
                    'to_parent_file_id': folder, 'to_drive_id': self.drive, 'auto_rename': False}
            batch = {'resource': 'file', 'requests': [{'id': video.file_id, 'method': 'POST', 'url': '/file/copy',
                     'headers': {'Content-Type': 'application/json'}, 'body': body}]}
            result = self.request(COPY, batch, token).get('responses')
            response = result[0] if isinstance(result, list) and len(result) == 1 and isinstance(result[0], dict) else {}
            returned = response.get('body')
            new_id = returned.get('file_id') if isinstance(returned, dict) else None
            if (response.get('id') != video.file_id or response.get('status') not in (200, 201)
                    or not valid_id(new_id) or new_id == video.file_id):
                raise AliyunOriginalError('阿里云盘未确认选定原文件的转存 ID。')
            self.register(folder, new_id)
            self.check_cancel()
            current = self.list_files(folder)
            row = current.get(new_id, {})
            if (set(current) != {new_id} or row.get('type') != 'file' or row.get('name') != video.parts[-1]
                    or row.get('parent_file_id') != folder or row.get('size') != video.size
                    or row.get('from_share_id') not in (None, '', share_id)):
                raise AliyunOriginalError('阿里云盘已转存文件与选集的目录、名称或大小不一致。')
            self.progress('phase', '获取阿里云盘原文件下载地址')
            if signer is not None:
                return signer(folder, new_id, video.size)
            payload = {'drive_id': self.drive, 'file_id': new_id, 'expire_sec': 7200}
            media = self.request(DOWNLOAD, payload)
            if (media.get('file_id') != new_id or media.get('drive_id') != self.drive
                    or media.get('size') != video.size or media.get('method') != 'GET'):
                raise AliyunOriginalError('阿里云盘下载响应与转存的原文件不一致。')
            candidates = [media.get(name) for name in ('cdn_url', 'url', 'download_url')]
            if not any(candidates):
                raise AliyunOriginalError('阿里云盘未向当前网页登录返回原文件地址；转存已完成。请配置阿里云盘开放平台授权，或单独选择 HLS 转码预览。')
            url = next((candidate for candidate in candidates if aliyun_original_url(candidate)), None)
        if not aliyun_original_url(url):
            raise AliyunOriginalError('阿里云盘未返回受支持的原文件媒体域。')
        return AliyunOriginalSource(url, {'Referer': ALIYUN_ORIGIN + '/'}, video.size)
