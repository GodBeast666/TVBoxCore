"""Resolve exact UC share files with the analyzer's saved UC web session."""

import json
from http.cookiejar import CookieJar, DefaultCookiePolicy
from http.client import HTTPException
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import HTTPCookieProcessor, ProxyHandler, Request, build_opener

from source_cloud_login import CloudCache, SESSION_NAMES, playback_cookie_header
from source_cloud_transfer import NoRedirect, TransferError, share_episode
from source_playback import MediaRedirect, media_prefix, stream_url


ORIGIN = 'https://drive.uc.cn'
BASE = 'https://pc-api.uc.cn/1/clouddrive/'
USER_AGENT = ('Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 '
              '(KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36')


def uc_episode(episode):
    return share_episode(episode, 'uc')


class UcMediaSource(tuple):
    """A media pair issued by the authenticated UC adapter, not by a Spider."""


class UcPlayback:
    def __init__(self, directory, progress, check_cancel):
        self.rows = CloudCache(directory).load('uc')
        self.progress = progress
        self.check_cancel = check_cancel
        # Keep response cookies in this resolver and respect their domain and path.
        self.response_cookies = CookieJar(DefaultCookiePolicy(
            strict_ns_domain=DefaultCookiePolicy.DomainStrictNonDomain))
        self.api = build_opener(ProxyHandler({}), NoRedirect(), HTTPCookieProcessor(self.response_cookies))
        self.media = build_opener(ProxyHandler({}), MediaRedirect())
        self.headers = {'Referer': ORIGIN + '/', 'User-Agent': USER_AGENT}

    def request(self, path, stage, *, query=None, data=None, authenticated=True):
        self.check_cancel()
        url = BASE + path + '?' + urlencode({'pr': 'UCBrowser', 'fr': 'pc', **(query or {})})
        headers = {**self.headers, 'Origin': ORIGIN, 'Accept': 'application/json'}
        if data is not None:
            headers['Content-Type'] = 'application/json'
        request = Request(url, data=json.dumps(data).encode() if data is not None else None, headers=headers)
        if authenticated:
            self.add_cookies(request)
        limit = 4 * 1024 * 1024
        try:
            with self.api.open(request, timeout=12) as response:
                raw = response.read(limit + 1)
                if len(raw) > limit:
                    raise ValueError('response too large')
                document = json.loads(raw)
        except HTTPError as error:
            error.close()
            raise TransferError(f'UC {stage}失败（HTTP {error.code}）。') from None
        except (OSError, HTTPException, ValueError, RecursionError):
            raise TransferError(f'UC {stage}失败（请求失败或响应格式异常）。') from None
        if not isinstance(document, dict) or type(document.get('code')) is not int or document['code'] != 0:
            code = document.get('code') if isinstance(document, dict) else None
            reason = f'服务代码 {code}' if type(code) is int else '响应格式异常'
            raise TransferError(f'UC {stage}失败（{reason}）。')
        return document.get('data')

    def add_cookies(self, request):
        self.response_cookies.add_cookie_header(request)
        renewed = request.get_header('Cookie', '')
        saved = playback_cookie_header(self.rows, request.full_url, renewed)
        if saved:
            request.add_unredirected_header('Cookie', '; '.join(filter(None, (renewed, saved))))

    def share_file(self, share, token, item):
        parent = item['pdir_fid']
        for page in range(1, 21):
            data = self.request('share/sharepage/detail', '读取分享目录', query={
                'pwd_id': share, 'stoken': token, 'pdir_fid': parent, 'force': 0, '_page': page, '_size': 50,
                '_fetch_banner': 0, '_fetch_share': 0, '_fetch_total': 1,
            })
            rows = data.get('list') if isinstance(data, dict) else None
            if not isinstance(rows, list):
                break
            for row in rows:
                if (isinstance(row, dict) and row.get('fid') == item['fid']
                        and row.get('file_name') == item['file_name'] and row.get('dir') is False):
                    file_token = row.get('share_fid_token') or row.get('fid_token')
                    if isinstance(file_token, str) and 1 <= len(file_token) <= 4096:
                        return file_token
            if len(rows) < 50:
                break
        raise TransferError('UC 分享中没有找到匹配的媒体文件。')

    def play(self, item):
        header = playback_cookie_header(self.rows, BASE + 'file/download')
        if not any(part.partition('=')[0] in SESSION_NAMES['uc'] for part in header.split('; ')):
            raise TransferError('UC 没有可复用的登录缓存，请在网盘登录页扫码。')
        self.progress('phase', '使用已保存的 UC 会话读取分享')
        share = item['sId']
        data = self.request('share/sharepage/token', '打开分享',
                            data={'pwd_id': share, 'passcode': ''}, authenticated=False)
        token = data.get('stoken') if isinstance(data, dict) else None
        if not isinstance(token, str) or not 1 <= len(token) <= 4096:
            raise TransferError('UC 未返回可用的分享授权。')
        file_token = self.share_file(share, token, item)
        self.progress('phase', '读取 UC 分享媒体')
        data = self.request('file/download', '获取媒体地址', data={
            'fids': [item['fid']], 'fid_token_list': [file_token], 'pwd_id': share, 'stoken': token,
        })
        row = data[0] if isinstance(data, list) and len(data) == 1 else None
        value = row.get('download_url') if isinstance(row, dict) else None
        try:
            parts = stream_url(value)
        except ValueError:
            raise TransferError('UC 未返回可用的媒体地址。') from None
        host = parts.hostname
        if parts.scheme != 'https' or parts.port not in (None, 443) or not (host == 'uc.cn' or host.endswith('.uc.cn')):
            raise TransferError('UC 返回的媒体地址超出已支持的域名。')
        url = parts.geturl()
        headers = dict(self.headers)
        request = Request(url, headers={**headers, 'Range': 'bytes=0-511', 'Accept-Encoding': 'identity'})
        self.add_cookies(request)
        if cookie := request.get_header('Cookie'):
            headers['Cookie'] = cookie
        self.check_cancel()
        try:
            with self.media.open(request, timeout=12) as response:
                if not media_prefix(response.read(512)):
                    raise TransferError('UC 媒体地址未返回可识别的视频数据。')
        except HTTPError as error:
            error.close()
            raise TransferError(f'UC 媒体请求失败（HTTP {error.code}）。') from None
        except (OSError, HTTPException):
            raise TransferError('UC 媒体请求失败或超时。') from None
        return UcMediaSource((url, headers))
