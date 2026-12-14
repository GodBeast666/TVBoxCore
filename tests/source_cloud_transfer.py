"""Transfer selected share files into the analyzer's own cloud folders."""

import json
import re
import time
from contextlib import contextmanager
from http.client import HTTPException
from http.cookiejar import CookieJar
from urllib.error import HTTPError
from urllib.parse import urlencode, urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, Request, build_opener

from source_cloud_login import CloudCache, line_provider_matches, playback_cookie_header, provider_cookies


FOLDER = 'TVbox-Core'
ORIGIN = 'https://pan.quark.cn/'
BASE = 'https://drive-pc.quark.cn/1/clouddrive/'
DESKTOP_UA = ('Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 '
              '(KHTML, like Gecko) quark-cloud-drive/2.5.20 Chrome/100.0.4896.160 '
              'Electron/18.3.5.4-b478491100 Safari/537.36 Channel/pckk_other_ch')
MEDIA = ('.mp4', '.mkv', '.mov', '.avi', '.webm', '.ts', '.m4v', '.flv', '.wmv', '.mpg')


class TransferError(ValueError):
    pass


class QuarkOriginalSource(tuple):
    def __new__(cls, url, headers, size):
        result = super().__new__(cls, (url, headers))
        result.size = size
        return result


def quark_original_url(url):
    from source_playback import stream_url

    if not isinstance(url, str) or len(url) > 8192 or any(ord(c) <= 32 or ord(c) == 127 for c in url):
        return False
    try:
        parts = stream_url(url)
        return (parts.scheme == 'https' and parts.port in (None, 443) and not parts.fragment
                and bool(re.fullmatch(r'(?:dl-[a-z0-9-]+\.)?drive\.quark\.cn', parts.hostname)))
    except ValueError:
        return False


def quark_original_handoff(relay, source, check_cancel):
    """Keep credentials in the loopback relay and verify exact source-file ranges."""
    from source_playback import media_prefix

    url, headers = source
    local = relay.register(url, headers, scope=quark_original_url)
    transport = build_opener(ProxyHandler({}), NoRedirect())
    for offset in (0, source.size // 2):
        check_cancel()
        length = min(1024, source.size - offset)
        end = offset + length - 1
        request = Request(local, headers={'Range': f'bytes={offset}-{end}'})
        try:
            with transport.open(request, timeout=12) as response:
                mime = response.headers.get_content_type()
                if (response.status != 206 or response.headers.get('Content-Range') != f'bytes {offset}-{end}/{source.size}'
                        or response.headers.get('Content-Encoding', 'identity').lower() != 'identity'
                        or not (mime.startswith('video/') or mime in ('application/octet-stream', 'binary/octet-stream'))):
                    raise TransferError('夸克未返回与原文件匹配的 Range 数据。')
                data = response.read(length + 1)
                if len(data) != length or (offset == 0 and (not media_prefix(data)
                        or data.removeprefix(b'\xef\xbb\xbf').startswith(b'#EXTM3U'))):
                    raise TransferError('夸克原文件读取不完整或不是已识别的媒体格式。')
        except HTTPError as error:
            error.close()
            raise TransferError(f'夸克原文件 Range 请求返回 HTTP {error.code}。') from None
        except (OSError, HTTPException):
            raise TransferError('夸克原文件 Range 请求失败或超时。') from None
    check_cancel()
    return local


def valid_id(value):
    return isinstance(value, str) and bool(re.fullmatch(r'[a-zA-Z0-9_-]{1,128}', value))


def share_episode(episode, provider):
    if not episode.id.startswith('{') or len(episode.id) > 16384:
        return None
    try:
        item = json.loads(episode.id)
    except (ValueError, RecursionError):
        return None
    if not isinstance(item, dict) or not line_provider_matches(provider, episode.line, item.get('flag')):
        return None
    if not all(valid_id(item.get(field)) for field in ('sId', 'fid', 'pdir_fid')) or item['fid'] == '0':
        return None
    name = item.get('file_name')
    return item if isinstance(name, str) and len(name) <= 512 and name.lower().endswith(MEDIA) else None


def quark_episode(episode):
    return share_episode(episode, 'quark')

def preview_url(data):
    entries = data.get('video_list')
    if not isinstance(entries, list):
        raise TransferError('夸克未返回可播放的视频预览。')
    preferred = data.get('default_resolution')
    for entry in sorted((row for row in entries if isinstance(row, dict)),
                        key=lambda row: row.get('resolution') != preferred):
        info = entry.get('video_info')
        if entry.get('accessable') is not True or not isinstance(info, dict) or info.get('success') is not True:
            continue
        url = info.get('url')
        if not isinstance(url, str) or not url.startswith('https://') or any(ord(char) < 33 or ord(char) == 127 for char in url):
            continue
        try:
            parts = urlsplit(url)
            if parts.hostname and parts.port in (None, 443) and parts.username is None:
                return url
        except ValueError:
            continue
    raise TransferError('夸克没有为当前帐号返回可用的预览线路。')


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


@contextmanager
def transfer_lock(cache, provider='quark'):
    import msvcrt
    cache.directory.mkdir(parents=True, exist_ok=True)
    with (cache.directory / f'{provider}-transfer.lock').open('a+b') as handle:
        handle.seek(0)
        try:
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError:
            raise TransferError('该网盘的转存任务仍在运行，请稍后重试。') from None
        try:
            yield
        finally:
            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)


class QuarkTransfer:
    def __init__(self, directory, progress, check_cancel):
        self.cache = CloudCache(directory)
        self.marker = self.cache.directory / 'quark.transfer.dpapi'
        self.rows = self.cache.load('quark')
        self.progress = progress
        self.check_cancel = check_cancel
        self.opener = build_opener(ProxyHandler({}), NoRedirect())

    def apply_session_update(self, response, request):
        # The download API can issue a domain-wide session cookie that was absent
        # from the QR login. Preserve its actual scope for subsequent CDN requests.
        jar = CookieJar()
        jar.extract_cookies(response, request)
        for cookie in jar:
            if cookie.name != '__puus' or not cookie.value:
                continue
            updated = provider_cookies('quark', [dict(name=cookie.name, value=cookie.value,
                domain=cookie.domain, path=cookie.path, expires=cookie.expires if cookie.expires is not None else -1)])
            if updated:
                self.rows = [r for r in self.rows if (r['name'], r['domain'], r['path']) !=
                             (cookie.name, cookie.domain, cookie.path)] + updated

    def request(self, path, stage, *, query=None, data=None, original=False):
        self.check_cancel()
        url = BASE + path + '?' + urlencode({'pr': 'ucpro', 'fr': 'pc', **(query or {})})
        cookie = playback_cookie_header(self.rows, url)
        if not cookie:
            raise TransferError('夸克没有可复用的登录缓存。')
        headers = {'Accept': 'application/json', 'Content-Type': 'application/json', 'Referer': ORIGIN, 'Cookie': cookie}
        if original:
            headers.update({'User-Agent': DESKTOP_UA, 'Origin': ORIGIN.rstrip('/')})
        request = Request(url, data=json.dumps(data).encode('utf-8') if data is not None else None, headers=headers)
        limit = 4 * 1024 * 1024
        try:
            with self.opener.open(request, timeout=10) as response:
                raw = response.read(limit + 1)
                if len(raw) > limit:
                    raise ValueError
                document = json.loads(raw)
                if isinstance(document, dict) and document.get('code') == 0 and document.get('status') == 200:
                    self.apply_session_update(response, request)
        except (OSError, ValueError, RecursionError) as error:
            status = getattr(error, 'code', None)
            reason = f'HTTP {status}' if type(status) is int else '请求失败或超时'
            raise TransferError(f'夸克{stage}：{reason}。') from None
        payload = document.get('data') if isinstance(document, dict) else None
        if (not isinstance(document, dict) or document.get('status') != 200 or type(document.get('code')) is not int
                or document['code'] != 0 or not isinstance(payload, list if original else dict)):
            code = document.get('code') if isinstance(document, dict) else None
            reason = f'服务代码 {code}' if type(code) is int and code else '响应格式异常'
            raise TransferError(f'夸克{stage}：{reason}。')
        return payload

    def list_files(self, path, stage, **query):
        seen = set()
        for page in range(1, 21):
            rows = self.request(path, stage, query={**query, '_page': page, '_size': 50}).get('list')
            if not isinstance(rows, list):
                break
            for row in rows:
                fid = row.get('fid') if isinstance(row, dict) else None
                if not valid_id(fid) or fid == '0' or fid in seen:
                    raise TransferError(f'夸克{stage}：文件列表不一致。')
                seen.add(fid)
                yield row
            if len(rows) < 50:
                return
        raise TransferError(f'夸克{stage}：无法完整读取文件列表。')

    def workspace(self, *, create=True):
        registered = CloudCache._read_payload('quark', self.marker)
        stored = registered.get('folder') if registered else None

        def matches():
            return [row for row in self.list_files('file/sort', '核对转存目录', pdir_fid='0')
                    if row.get('file_name') == FOLDER]

        folders = matches()
        if not folders and create:
            made = self.request('file', '创建转存目录', data={'pdir_fid': '0', 'file_name': FOLDER,
                                                            'dir_path': '', 'dir_init_lock': False})
            stored = made.get('fid')
            if not valid_id(stored) or stored == '0':
                raise TransferError('夸克未返回可登记的转存目录。')
            CloudCache._write(self.marker, {'v': 1, 'provider': 'quark', 'folder': stored},
                              lambda path: CloudCache._read_payload('quark', path).get('folder') == stored)
            folders = matches()
        if (len(folders) != 1 or stored != folders[0]['fid'] or folders[0].get('dir') is not True
                or folders[0].get('pdir_fid') != '0'):
            raise TransferError('TVbox-Core 不是本工具登记的网盘根目录下的转存文件夹；未清理。')
        return stored

    def wait_task(self, task, stage):
        if not valid_id(task):
            raise TransferError(f'夸克{stage}：未返回任务 ID。')
        for attempt in range(20):
            reply = self.request('task', stage, query={'task_id': task, 'retry_index': attempt})
            if reply.get('status') == 2:
                return reply
            if reply.get('status') not in (0, 1):
                raise TransferError(f'夸克{stage}：任务失败。')
            time.sleep(.4)
        raise TransferError(f'夸克{stage}：等待任务超时。')

    def children(self, folder):
        return list(self.list_files('file/sort', '读取转存目录', pdir_fid=folder))

    def clean(self, folder):
        old = self.children(folder)
        if any(row.get('pdir_fid') != folder or row.get('dir') is not False for row in old):
            raise TransferError('TVbox-Core 内有子目录或归属不明的文件；未清理。')
        for start in range(0, len(old), 50):
            self.wait_task(self.request('file/delete', '清理转存目录', data={
                'action_type': 2, 'filelist': [row['fid'] for row in old[start:start + 50]], 'exclude_fids': []
            }).get('task_id'), '清理转存目录')
        if old and self.children(folder):
            raise TransferError('TVbox-Core 仍有旧文件；未提交本次转存。')

    def preview(self, fid):
        if not valid_id(fid) or fid == '0':
            raise TransferError('夸克预览文件 ID 无效。')
        preview = self.request('file/v2/play', '预览转存文件', data={
            'fid': fid, 'resolutions': 'normal,low,high,super,2k,4k', 'supports': 'fmp4,m3u8'})
        return preview_url(preview), {'Referer': ORIGIN}

    def original(self, row):
        from source_playback import positive_media_size

        fid, size = row.get('fid'), positive_media_size(row.get('size'))
        if not valid_id(fid) or fid == '0' or size is None or size < 1024 or row.get('dir') is not False:
            raise TransferError('缺少夸克转存文件 ID 或精确大小，未请求原文件。')
        entries = self.request('file/download', '获取原文件地址', data={'fids': [fid]}, original=True)
        reply = entries[0] if len(entries) == 1 and isinstance(entries[0], dict) else {}
        url = reply.get('download_url')
        if (reply.get('fid') != fid or reply.get('pdir_fid') != row.get('pdir_fid')
                or positive_media_size(reply.get('size')) != size or not quark_original_url(url)):
            raise TransferError('夸克下载响应与已转存的原文件不一致，未使用转码预览代替。')
        cookie = playback_cookie_header(self.rows, url)
        if not cookie:
            raise TransferError('夸克没有可用于原文件下载域的登录缓存。')
        return QuarkOriginalSource(url, {'Referer': ORIGIN, 'User-Agent': DESKTOP_UA, 'Cookie': cookie}, size)

    def transfer(self, item):
        from source_playback import positive_media_size

        self.progress('phase', '验证夸克会话与片源分享')
        self.request('file/sort', '验证缓存登录', query={'pdir_fid': '0', '_page': 1, '_size': 1})
        share, parent, fid = (item[key] for key in ('sId', 'pdir_fid', 'fid'))
        token = self.request('share/sharepage/token', '打开分享', data={'pwd_id': share, 'passcode': ''}).get('stoken')
        if not isinstance(token, str) or not 1 <= len(token) <= 4096:
            raise TransferError('夸克未返回可用的分享授权。')
        row = next((row for row in self.list_files('share/sharepage/detail', '查找分享文件',
                                                  pwd_id=share, stoken=token, pdir_fid=parent)
                    if row['fid'] == fid and row.get('file_name') == item['file_name'] and row.get('dir') is False), None)
        file_token = row.get('share_fid_token') if row else None
        if not isinstance(file_token, str) or not 1 <= len(file_token) <= 4096:
            raise TransferError('夸克分享中没有可转存的目标文件。')
        with transfer_lock(self.cache):
            self.progress('phase', '核对并清理 TVbox-Core')
            folder = self.workspace()
            self.clean(folder)
            self.progress('phase', '转存片源到 TVbox-Core')
            task = self.request('share/sharepage/save', '提交转存', data={
                'fid_list': [fid], 'fid_token_list': [file_token], 'to_pdir_fid': folder,
                'pwd_id': share, 'stoken': token, 'pdir_fid': parent, 'scene': 'link'})
            result = self.wait_task(task.get('task_id'), '等待转存')
            saved = result.get('save_as')
            ids = saved.get('save_as_top_fids') if isinstance(saved, dict) else None
            if not isinstance(ids, list) or len(ids) != 1 or not valid_id(ids[0]) or ids[0] in ('0', folder, fid):
                raise TransferError('夸克未确认转存后的文件 ID。')
            self.progress('phase', '读取已转存的媒体文件')
            copies = self.children(folder)
            if (len(copies) != 1 or copies[0]['fid'] != ids[0] or copies[0].get('pdir_fid') != folder
                    or copies[0].get('file_name') != item['file_name']
                    or ((share_size := positive_media_size(row.get('size'))) is not None
                        and positive_media_size(copies[0].get('size')) != share_size)):
                raise TransferError('TVbox-Core 中的文件与本次转存结果不一致。')
            self.progress('phase', '获取夸克转存文件原始下载地址')
            return self.original(copies[0])
