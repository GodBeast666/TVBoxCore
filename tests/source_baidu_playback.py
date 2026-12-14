"""Resolve exact Baidu shared files without writing to the account's drive."""

import hashlib
import json
import re
import time
from dataclasses import dataclass
from http.client import HTTPException
from http.cookiejar import CookieJar, DefaultCookiePolicy
from itertools import islice
from urllib.error import HTTPError
from urllib.parse import parse_qsl, quote, unquote, urlencode, urlsplit
from urllib.request import HTTPCookieProcessor, ProxyHandler, Request, build_opener

from source_cloud_login import CloudCache, line_provider_matches, playback_cookie_header
from source_cloud_transfer import NoRedirect
from source_playback import MediaRedirect, stream_url


ORIGIN = 'https://pan.baidu.com/'
USER_API = 'https://mbd.baidu.com/userx/v1/info/get?appname=baiduboxapp&fields=%5B%22bg_image%22,%22member%22,%22uid%22,%22avatar%22,%22avatar_member%22%5D&lang=zh-cn'
SHARE_API = ORIGIN + 'share/list'
API_UA = 'netdisk;12.24.6;WinBox;android-android;12;JSbridge4.4.0;jointBridge;1.1.0'
WEB_UA = ('Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 '
          '(KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36')
MEDIA_UA = 'netdisk;P2SP;3.0.0;windows;;;'
DEVICE = '73CED981D0F186D12BC18CAE1684FFD5|VSRCQTF6W'
VERSION = '11.30.2'


class BaiduPlaybackError(ValueError):
    pass


@dataclass(frozen=True)
class BaiduSharedFile:
    share_id: str
    uk: str
    fsid: str
    sekey: str


@dataclass(frozen=True)
class BaiduShareLink:
    short: str
    password: str


def baidu_share_link(value):
    try:
        parts = stream_url(value)
        match = re.fullmatch(r'/s/(1[A-Za-z0-9_-]{6,63})/?', parts.path)
        if (parts.scheme != 'https' or parts.hostname not in ('pan.baidu.com', 'yun.baidu.com')
                or parts.port not in (None, 443) or len(parts.query) > 2048 or not match):
            return None
        pairs = parse_qsl(parts.query, keep_blank_values=True, max_num_fields=12, errors='strict')
        passwords = [val for key, val in pairs if key in ('pwd', 'password', 'passcode')]
        if passwords and (len(passwords) != 1 or not re.fullmatch(r'[A-Za-z0-9]{4}', passwords[0])):
            return None
        return BaiduShareLink(match[1], passwords[0] if passwords else '')
    except ValueError:
        return None


def numeric_id(value):
    if isinstance(value, str) or type(value) is int:
        text = str(value)
        if re.fullmatch(r'[0-9]{1,24}', text) and text.strip('0'):
            return text
    return None


def baidu_episode(episode):
    if not episode.id.startswith('{') or len(episode.id) > 16384:
        return None
    try:
        row = json.loads(episode.id)
    except (ValueError, RecursionError):
        return None
    if (not isinstance(row, dict) or not line_provider_matches('baidu', episode.line, row.get('flag'))
            or row.get('isdir') not in (None, False, 0, '0')):
        return None
    ids = [numeric_id(row.get(key)) for key in ('share_id', 'uk', 'fs_id')]
    sekey = row.get('seKey') or row.get('sekey')
    if all(ids) and isinstance(sekey, str) and 0 < len(sekey) <= 4096:
        try:
            sekey = unquote(sekey, errors='strict')
        except UnicodeError:
            return None
        if re.fullmatch(r'[!-~]+', sekey):
            return BaiduSharedFile(*ids, sekey)
    return None


def share_page_files(text, sekey, *, directories=None):
    """Read the file list as structured data so names never inherit another row's ID."""
    results = {}
    roots = set()
    decoder = json.JSONDecoder()
    # Baidu also assigns the object to version-dependent script variables. Only decode
    # bounded JSON candidates before a file-list key; never execute the page's script.
    for script in re.finditer(r'<script\b[^>]*>(.*?)</script\s*>', text, re.I | re.S):
        source = script[1]
        for file_key in islice(re.finditer(r'"(?:file_list|fileList)"\s*:', source), 4):
            before = max(0, file_key.start() - 16384)
            starts = [m.start() for m in re.finditer(r'\{\s*"', source[before:file_key.start() + 1])]
            for start in reversed(starts[-64:]):
                try:
                    page, end = decoder.raw_decode(source, before + start)
                except (ValueError, RecursionError):
                    continue
                if (end <= file_key.start() or 'shareid' not in page
                        or not page.keys() & {'file_list', 'fileList'}):
                    continue
                ids = numeric_id(page.get('shareid')), numeric_id(page.get('share_uk') or page.get('uk'))
                if not all(ids):
                    continue
                roots.add(ids)
                for file, name in structured_share_files(page, sekey, directories=directories):
                    if file in results and results[file] != name:
                        raise BaiduPlaybackError('百度分享页返回了冲突的文件信息。')
                    results[file] = name
                break
    if len(roots) > 1:
        raise BaiduPlaybackError('百度分享页返回了多个共享目录，未自动选取。')
    return [(name, file) for file, name in results.items()]


def directory_path(value):
    return (isinstance(value, str) and 1 < len(value) <= 2048 and value.startswith('/')
            and all(part and part not in ('.', '..') for part in value[1:].split('/'))
            and not any(ord(char) < 32 or char == '\\' for char in value))


def structured_share_files(page, sekey, *, directories=None, parent=None):
    share_id = numeric_id(page.get('shareid'))
    uk = numeric_id(page.get('share_uk') or page.get('uk'))
    files = page.get('file_list')
    if isinstance(files, dict):
        files = files.get('list')
    if not isinstance(files, list):
        files = page.get('fileList')
    if not share_id or not uk or not isinstance(files, list) or len(files) > 2000:
        return
    for row in files:
        if not isinstance(row, dict) or type(row.get('isdir')) not in (int, str):
            continue
        is_folder = str(row['isdir']) == '1'
        if is_folder and directories is not None:
            path = row.get('path')
            if directory_path(path) and (parent is None or path.rpartition('/')[0] == parent):
                directories.add((share_id, uk, path))
        if str(row['isdir']) != '0':
            continue
        fsid, name = numeric_id(row.get('fs_id')), row.get('server_filename')
        if (not fsid or not isinstance(name, str) or len(name) > 512
                or any(ord(char) < 32 for char in name)
                or not re.search(r'\.(mkv|mp4|ts|avi|rmvb|flv|mov|wmv|m4v|webm|m2ts)$', name, re.I)):
            continue
        yield BaiduSharedFile(share_id, uk, fsid, sekey), name


def share_signature(bduss, uid, stamp):
    def sha1(value):
        return hashlib.sha1(value.encode('utf-8')).hexdigest()

    return sha1(sha1(bduss) + uid + 'ebrcUYiuxaZv2XGu7KIYKxUrqfnOfpDF' + stamp
                + DEVICE + VERSION + 'ae5821440fab5e1a61a025f014bd8972')


def media_address(value):
    try:
        parts = stream_url(value)
        if (parts.scheme == 'https' and parts.port in (None, 443) and not parts.fragment
                and any(parts.hostname == root or parts.hostname.endswith('.' + root)
                        for root in ('baidu.com', 'baidupcs.com'))):
            return parts.geturl()
    except ValueError:
        pass
    return None


class BaiduMediaRedirect(MediaRedirect):
    def redirect_request(self, request, fp, code, message, headers, target):
        if not media_address(target):
            raise BaiduPlaybackError('百度媒体重定向目标超出支持的 HTTPS 域名。')
        return super().redirect_request(request, fp, code, message, headers, target)


class BaiduBareRedirect(MediaRedirect):
    def redirect_request(self, request, fp, code, message, headers, target):
        if not media_address(target):
            raise BaiduPlaybackError('Invalid bare media redirect')
        host = urlsplit(target).hostname
        if host not in ('d.pcs.baidu.com', 'baidupcs.com') and not host.endswith('.baidupcs.com'):
            raise BaiduPlaybackError('Invalid bare media redirect')
        return super().redirect_request(request, fp, code, message, headers, target)


class _BaiduMediaSource(tuple):
    """Keep the playback pair API; only the Baidu resolver adds verified size metadata."""

    def __new__(cls, url, headers, total):
        result = super().__new__(cls, (url, headers))
        result.total = total
        return result


def read_media_range(opener, url, headers, offset, size, timeout):
    end = offset + size - 1
    request = Request(url, headers={**headers, 'Range': f'bytes={offset}-{end}', 'Accept-Encoding': 'identity'})
    with opener.open(request, timeout=timeout) as response:
        content_range = response.headers.get('Content-Range', '')
        match = re.fullmatch(rf'bytes {offset}-{end}/([1-9][0-9]{{0,19}})', content_range, re.I)
        mime = response.headers.get_content_type()
        encoding = response.headers.get('Content-Encoding', 'identity').strip().lower()
        if (response.status != 206 or not match or int(match[1]) <= end or encoding != 'identity'
                or re.search(r'^text/|json|xml', mime, re.I)):
            raise BaiduPlaybackError('百度媒体地址未返回匹配的 Range 数据。')
        data = response.read(size + 1)
        if len(data) != size:
            raise BaiduPlaybackError('百度媒体地址未返回匹配的 Range 数据。')
        return int(match[1]), data


def baidu_direct_handoff(source, check_cancel):
    """Return a sanitized decision for a resolver-owned original entry, not its CDN URL."""
    if not isinstance(source, _BaiduMediaSource):
        return None
    url, headers = source
    if not media_address(url) or urlsplit(url).hostname != 'd.pcs.baidu.com':
        return None
    check_cancel()
    bare = build_opener(ProxyHandler({}), BaiduBareRedirect())
    reference = build_opener(ProxyHandler({}), BaiduMediaRedirect())
    result = {'mode': 'relay'}
    try:
        for probe, offset in (('first', 0), ('seek', min(source.total - 1, 1024 * 1024))):
            size = min(512, source.total - offset)
            result['probe'] = probe
            result['request'] = 'bare'
            check_cancel()
            total, data = read_media_range(bare, url, {}, offset, size, 4)
            if total != source.total:
                result['reason'] = 'size_mismatch'
                break
            result['request'] = 'reference'
            check_cancel()
            ref_total, ref_data = read_media_range(reference, url, headers, offset, size, 4)
            if (ref_total, ref_data) != (total, data):
                result['reason'] = 'reference_mismatch'
                break
        else:
            result = {'mode': 'direct'}
    except HTTPError as error:
        error.close()
        result.update(reason='http', http_status=error.code)
    except BaiduPlaybackError:
        result['reason'] = 'invalid_response'
    except (OSError, HTTPException, ValueError):
        result['reason'] = 'request_failed'
    check_cancel()
    return result


class BaiduPlayback:
    def __init__(self, directory, progress, check_cancel):
        self.rows = CloudCache(directory).load('baidu')
        self.progress = progress
        self.check_cancel = check_cancel
        self.api = build_opener(ProxyHandler({}), NoRedirect())
        self.media = build_opener(ProxyHandler({}), BaiduMediaRedirect())

    def request(self, url, stage, *, existing=''):
        self.check_cancel()
        cookie = playback_cookie_header(self.rows, url, existing)
        if not cookie:
            raise BaiduPlaybackError(f'百度{stage}：该接口没有可用的缓存会话。')
        headers = {'Cookie': '; '.join(filter(None, (existing, cookie))), 'User-Agent': API_UA,
                   'Referer': ORIGIN, 'Accept': 'application/json'}
        try:
            with self.api.open(Request(url, headers=headers), timeout=8) as response:
                limit = 4 * 1024 * 1024
                data = response.read(limit + 1)
                if len(data) > limit:
                    raise ValueError
                document = json.loads(data)
                if not isinstance(document, dict):
                    raise ValueError
                return document
        except HTTPError as error:
            error.close()
            raise BaiduPlaybackError(f'百度{stage}失败（HTTP {error.code}）。') from None
        except (OSError, HTTPException, ValueError, RecursionError):
            raise BaiduPlaybackError(f'百度{stage}失败（请求失败或响应格式异常）。') from None

    def list_shared_videos(self, link):
        self.progress('phase', '读取百度分享中的视频文件')
        jar = CookieJar(DefaultCookiePolicy(strict_ns_domain=DefaultCookiePolicy.DomainStrictNonDomain))
        browser = build_opener(ProxyHandler({}), NoRedirect(), HTTPCookieProcessor(jar))

        def fetch(path, stage, *, body=None, referer=ORIGIN):
            self.check_cancel()
            request = Request(ORIGIN + path, data=body,
                              headers={'Referer': referer, 'User-Agent': WEB_UA, 'Accept-Encoding': 'identity'})
            if body is not None:
                request.add_header('Content-Type', 'application/x-www-form-urlencoded')
            jar.add_cookie_header(request)
            scoped = request.get_header('Cookie', '')
            saved = playback_cookie_header(self.rows, request.full_url, scoped)
            if not saved:
                raise BaiduPlaybackError('百度分享读取缺少可用的缓存会话。')
            request.add_unredirected_header('Cookie', '; '.join(filter(None, (scoped, saved))))
            try:
                with browser.open(request, timeout=8) as response:
                    limit = 4 * 1024 * 1024
                    raw = response.read(limit + 1)
                    if len(raw) > limit:
                        raise ValueError
                    return raw.decode('utf-8-sig')
            except HTTPError as error:
                error.close()
                raise BaiduPlaybackError(f'百度{stage}失败（HTTP {error.code}）。') from None
            except (OSError, ValueError, HTTPException):
                raise BaiduPlaybackError(f'百度{stage}失败（读取响应异常）。') from None

        if link.password:
            surl = link.short[1:]
            init = 'share/init?' + urlencode({'surl': surl})
            page = fetch(init, '打开提取页')
            stamp = re.search(r'(?:"t"|\bt)\s*[:=]\s*"?([0-9]{13})(?![0-9])', page)
            if not stamp:
                raise BaiduPlaybackError('百度分享提取页未返回可用的验证参数。')
            query = urlencode({'surl': surl, 't': stamp[1], 'channel': 'chunlei', 'web': 1, 'app_id': 250528,
                               'bdstoken': 'null', 'logid': '', 'clienttype': 0})
            body = urlencode({'pwd': link.password, 'vcode': '', 'vcode_str': ''}).encode('ascii')
            try:
                result = json.loads(fetch('share/verify?' + query, '验证提取码', body=body, referer=ORIGIN + init))
            except BaiduPlaybackError:
                raise
            except (ValueError, RecursionError):
                result = None
            if not isinstance(result, dict) or str(result.get('errno')) != '0':
                raise BaiduPlaybackError('百度没有接受该分享提取码。')

        share_path = 's/' + link.short
        page = fetch(share_path, '读取分享页')
        # Select only a share-verification cookie set on this operation's first-party requests.
        request = Request(ORIGIN + 'share/list')
        jar.add_cookie_header(request)
        keys = [field[7:] for field in request.get_header('Cookie', '').split('; ') if field.startswith('BDCLND=')]
        sekey = unquote(keys[0]) if len(keys) == 1 else ''
        if not re.fullmatch(r'[!-~]{1,4096}', sekey):
            raise BaiduPlaybackError('百度分享页没有返回本次有效分享会话。')
        directories = set()
        files = share_page_files(page, sekey, directories=directories)
        visited = set()
        # A share can wrap its files in a single root folder. Do not guess a folder
        # when it branches, and bound listing depth and pages independently.
        for _ in range(4):
            if files or len(directories) != 1:
                break
            share_id, uk, path = next(iter(directories))
            if path in visited:
                break
            visited.add(path)
            directories.clear()
            self.progress('phase', '读取百度分享子目录')
            files_by_id = {}
            for number in range(1, 6):
                query = urlencode({'uk': uk, 'shareid': share_id, 'dir': path, 'page': number, 'num': 100,
                                   'order': 'name', 'desc': 0, 'web': 1, 'clienttype': 0, 'channel': 'chunlei',
                                   'app_id': 250528})
                try:
                    doc = json.loads(fetch('share/list?' + query, '读取分享子目录', referer=ORIGIN + share_path))
                except BaiduPlaybackError:
                    raise
                except (ValueError, RecursionError):
                    doc = None
                if not isinstance(doc, dict) or str(doc.get('errno')) != '0' or not isinstance(doc.get('list'), list):
                    code = str(doc.get('errno')) if isinstance(doc, dict) else ''
                    suffix = f'（服务代码 {code}）' if re.fullmatch(r'-?[0-9]{1,8}', code) else ''
                    raise BaiduPlaybackError(f'百度未返回可用的分享子目录{suffix}。')
                rows = doc['list']
                child = {'shareid': share_id, 'share_uk': uk, 'file_list': rows}
                for file, name in structured_share_files(child, sekey, directories=directories, parent=path):
                    if file in files_by_id and files_by_id[file] != name:
                        raise BaiduPlaybackError('百度分享子目录返回了冲突的文件信息。')
                    files_by_id[file] = name
                if len(rows) < 100:
                    break
            else:
                raise BaiduPlaybackError('百度分享子目录文件过多，未自动选取。')
            files = [(name, file) for file, name in files_by_id.items()]
        if not files:
            raise BaiduPlaybackError('未能在百度分享根目录或单一路径下确认可播放文件。')
        return files

    def verify_range(self, url, headers, offset):
        self.check_cancel()
        try:
            total, _ = read_media_range(self.media, url, headers, offset, 1, 8)
            return total
        except HTTPError as error:
            error.close()
            raise BaiduPlaybackError(f'百度媒体请求失败（HTTP {error.code}）。') from None
        except (OSError, HTTPException):
            raise BaiduPlaybackError('百度媒体请求失败或超时。') from None

    def play(self, file):
        cache_cookie = playback_cookie_header(self.rows, USER_API)
        share_cookie = playback_cookie_header(self.rows, SHARE_API)
        bduss = next((pair[6:] for pair in share_cookie.split('; ') if pair.startswith('BDUSS=')), '')
        if not bduss or not cache_cookie:
            raise BaiduPlaybackError('百度缓存缺少签名分享所需的登录会话。')
        self.progress('phase', '验证已保存的百度会话')
        user = self.request(USER_API, '读取账号状态')
        data = user.get('data')
        fields = data.get('fields') if isinstance(data, dict) else None
        uid = numeric_id(fields.get('uid')) if isinstance(fields, dict) else None
        if str(user.get('errno')) != '0' or not uid:
            raise BaiduPlaybackError('百度缓存登录未通过账号验证。')
        self.progress('phase', '获取百度分享文件的媒体地址')
        share_sekey = 'BDCLND=' + quote(file.sekey, safe='')
        orders = [(file.share_id, file.uk)]
        if file.share_id != file.uk:
            orders.append((file.uk, file.share_id))
        for share_id, uk in orders:
            self.check_cancel()
            stamp = str(int(time.time() * 1000))
            query = urlencode({'shareid': share_id, 'uk': uk, 'fid': file.fsid, 'sekey': file.sekey,
                               'origin': 'dlna', 'devuid': DEVICE, 'clienttype': 1,
                               'channel': 'android_12_zhao_bd-netdisk_1024266h', 'version': VERSION,
                               'time': stamp, 'rand': share_signature(bduss, uid, stamp)})
            result = self.request(SHARE_API + '?' + query, '读取分享文件', existing=share_sekey)
            errno = str(result.get('errno'))
            if errno not in ('-7', '105'):
                break
        if errno != '0':
            code = errno if re.fullmatch(r'-?[0-9]{1,8}', errno) else '未知'
            raise BaiduPlaybackError(f'百度未返回可用的分享会话（服务代码 {code}）。')
        rows = result.get('list')
        matches = [row for row in rows if isinstance(row, dict) and numeric_id(row.get('fs_id')) == file.fsid
                   and str(row.get('isdir')) == '0'] if isinstance(rows, list) else []
        url = media_address(matches[0].get('dlink')) if len(matches) == 1 else None
        if not url:
            raise BaiduPlaybackError('百度分享结果未唯一定位到目标媒体。')
        headers = {'User-Agent': MEDIA_UA, 'Referer': ORIGIN}
        existing = share_sekey if urlsplit(url).hostname == 'pan.baidu.com' else ''
        if cookie := '; '.join(filter(None, (existing, playback_cookie_header(self.rows, url, existing)))):
            headers['Cookie'] = cookie
        self.progress('phase', '验证百度媒体首读与拖动')
        total = self.verify_range(url, headers, 0)
        if total <= 1 or self.verify_range(url, headers, min(total - 1, 1024 * 1024)) != total:
            raise BaiduPlaybackError('百度媒体的 Range 总长度不一致。')
        return _BaiduMediaSource(url, headers, total)
