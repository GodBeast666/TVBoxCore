"""Translate analyzer playback results to PotPlayer inputs."""

import base64
import io
import ipaddress
import json
import os
import re
import secrets
import shutil
import subprocess
import threading
import time
import xml.etree.ElementTree as ET
from collections import OrderedDict
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing, contextmanager
from dataclasses import dataclass
from http.client import HTTPException
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.error import HTTPError
from urllib.parse import parse_qsl, quote, urlencode, urljoin, urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, Request, build_opener

from source_cancellation import AnalysisCancelled
from source_aliyun_catalog import aliyun_share_link
from source_cloud_login import PROVIDERS, playback_cookie_header


@dataclass(frozen=True)
class Episode:
    line: str
    name: str
    id: str
    size_bytes: int | None = None


@dataclass(frozen=True)
class CatalogChoice:
    line: str
    name: str
    id: str


AUTH_FAILURE = '该线路未授权，请完成频道要求的登录后重试。'
NO_MEDIA = '频道未返回媒体地址。'
MAGNET_PLAYBACK = '频道返回了磁力链接，需要先由支持磁力的客户端解析出媒体地址。'
LOCAL_PROXY_UNAVAILABLE = '频道返回了未启动的本地播放代理。'
MEDIA_SUFFIXES = frozenset(('.m3u8', '.m3u', '.mpd', '.mp4', '.m4v', '.mkv', '.webm', '.mov', '.avi',
                            '.flv', '.ts', '.mpeg', '.mpg', '.wmv', '.mp3', '.m4a', '.aac', '.flac', '.ogg', '.opus', '.wav'))


class PlaybackAuthError(ValueError):
    pass


class MagnetPlaybackError(ValueError):
    pass


SIZE_LABEL = re.compile(r'^\[\s*(\d+(?:\.\d+)?)\s*(?:[kmgt]i?b|b)\s*\]\s*', re.I)


def positive_media_size(value):
    if isinstance(value, str) and re.fullmatch(r'[0-9]{1,19}', value.strip()):
        value = int(value)
    return value if type(value) is int and 0 < value < 2**63 else None


def episode_size(episode):
    if size := positive_media_size(episode.size_bytes):
        return size
    value = episode.id
    if not value.startswith('{') or len(value) > 16384:
        return None
    try:
        fields = json.loads(value)
    except (ValueError, RecursionError):
        return None
    if not isinstance(fields, dict):
        return None
    for key in ('size', 'file_size', 'size_bytes', 'fileSize'):
        if size := positive_media_size(fields.get(key)):
            return size
    return None


def episode_display_name(episode):
    """Format the selector label only; keep the spider's name and ID intact."""
    label = episode.name
    match = SIZE_LABEL.match(label)
    size = episode_size(episode)
    if not size and (not match or match[1].strip('0.')):
        return label
    name = (label[match.end():] if match else label).strip() or '播放'
    if not size:
        return f'[大小未知] {name}'
    for index, unit in reversed(list(enumerate(('B', 'KB', 'MB', 'GB', 'TB')))):
        if size >= 1024**index:
            text = str(size) if index == 0 else f'{size / 1024**index:.2f}'
            return f'[{text}{unit}] {name}'


def episode_list(rows, *, allow_media_fallback=True):
    entries = []
    for row in rows:
        start = len(entries)
        groups = str(row.get('vod_play_url') or '').split('$$$')
        flags = str(row.get('vod_play_from') or '').split('$$$')
        for index, group in enumerate(groups):
            line = flags[index] if index < len(flags) else ''
            for entry in re.split(r'#(?=[^#$/:?]{1,160}\$)', group):
                name, separator, value = entry.partition('$')
                if not separator or entry.lower().startswith(('https://', 'http://')):
                    name, value = '', entry
                if value.strip():
                    entries.append(Episode(line.strip(), name.strip() or '播放', value.strip()))
        if allow_media_fallback and len(entries) == start and (url := item_media_url(row)):
            entries.append(Episode(flags[0].strip(), '播放', url))
    return list(dict.fromkeys(entries))


def stream_url(value):
    if not isinstance(value, str) or not value or any(ord(char) < 32 or ord(char) == 127 for char in value):
        raise ValueError('没有可用的 HTTP(S) 媒体地址。')
    try:
        parts = urlsplit(value.strip())
        if (parts.scheme in ('http', 'https') and parts.hostname and parts.username is None and parts.password is None
                and not any(char.isspace() or char in '\\%' for char in parts.netloc)):
            port = parts.port
            netloc = parts.netloc
            if not netloc.isascii():
                netloc = parts.hostname.encode('idna').decode('ascii') + (f':{port}' if port is not None else '')
            safe = "/:!$&'()*+,;=@%"
            return parts._replace(netloc=netloc, path=quote(parts.path, safe=safe),
                                  query=quote(parts.query, safe=safe + '?'), fragment=quote(parts.fragment, safe=safe + '?'))
    except (ValueError, UnicodeError):
        pass
    raise ValueError('没有可用的 HTTP(S) 媒体地址。')


def direct_media_url(value):
    if isinstance(value, str):
        value = value.strip()
        try:
            if Path(stream_url(value).path).suffix.lower() in MEDIA_SUFFIXES:
                return value
        except ValueError:
            pass
    return None


def item_media_url(item):
    return next((url for key in ('vod_url', 'url', 'vod_id') if (url := direct_media_url(item.get(key)))), None)


def item_can_play(item):
    return bool(item.get('vod_play_url') or item.get('vod_id') not in (None, '') or item_media_url(item)
                or aliyun_share_link(item.get('vod_url')))


def item_is_folder(item):
    return str(item.get('vod_tag', '')).strip().lower() in ('1', 'folder', 'directory')


def player_method_unavailable(reason):
    return isinstance(reason, str) and (reason == 'playerContent 返回空'
            or reason.startswith('Spider method not found: playerContent(')
            or bool(re.search(r'NoSuchMethodException: [^\r\n]*\bplayerContent\b', reason)))


def can_use_direct_episode(stage, document):
    if stage['状态'] == '失败':
        return stage.get('播放方法不可用', False) or player_method_unavailable(stage.get('原因', ''))
    if isinstance(document, dict) and (any(document.get(key) for key in ('errMsg', 'msg', 'message', 'error'))
                                      or str(document.get('code')) in ('401', '403')):
        return False
    return (stage['状态'] in ('JSON', '空字符串')
            and playback_failure(document) in (NO_MEDIA, LOCAL_PROXY_UNAVAILABLE))


def unstarted_local_proxy(url):
    if not isinstance(url, str):
        return False
    try:
        parts = urlsplit(url)
    except ValueError:
        return False
    return (parts.scheme == 'http' and parts.netloc.lower() in ('127.0.0.1:-1', 'localhost:-1', '[::1]:-1')
            and parts.path == '/proxy')


def playback_url(document):
    value = document.get('url') if isinstance(document, dict) else document
    if isinstance(value, list):
        # The TVBox result can alternate display labels and quality URLs.
        inactive = ''
        for candidate in value:
            try:
                return stream_url(candidate).geturl()
            except ValueError:
                if not inactive and unstarted_local_proxy(candidate):
                    inactive = candidate
        return inactive
    return value


def inactive_proxy_parameters(document):
    if (not isinstance(document, dict) or any(document.get(key) for key in ('errMsg', 'msg', 'message', 'error'))
            or str(document.get('code')) in ('401', '403') or playback_failure(document) != LOCAL_PROXY_UNAVAILABLE):
        return {}
    try:
        pairs = parse_qsl(urlsplit(playback_url(document)).query, keep_blank_values=True, max_num_fields=16)
        params = dict(pairs)
        return params if len(params) == len(pairs) else {}
    except ValueError:
        return {}


def recover_acceleration_proxy(document, protected_ports=()):
    """Recover the selected media URL from a Spider's unowned acceleration wrapper."""
    if (not isinstance(document, dict) or playback_failure(document)
            or any(document.get(key) for key in ('errMsg', 'msg', 'message', 'error'))
            or str(document.get('code')) in ('401', '403')):
        return None
    try:
        wrapper = stream_url(playback_url(document))
        if (wrapper.scheme != 'http' or wrapper.hostname not in ('127.0.0.1', 'localhost', '::1')
                or not wrapper.port or wrapper.port in protected_ports
                or wrapper.path not in ('/proxy', '/kaiser') or wrapper.fragment
                or len(wrapper.query) > 32768):
            return None
        pairs = parse_qsl(wrapper.query, keep_blank_values=True, max_num_fields=8, errors='strict')
        params = dict(pairs)
        hints = {'thread', 'size', 'chunk'}
        if (len(params) != len(pairs) or params.keys() - (hints | {'url', 'remove'})
                or (wrapper.port != 8096 and not any(params.get(key) for key in hints))):
            return None
        target = stream_url(params.get('url'))
        if not external_media_host(target.hostname):
            return None
        return player_source({**document, 'url': target.geturl()})
    except ValueError:
        return None


def recover_hls_proxy(document, params):
    if params.get('do') != 'm3u8' or params.keys() - {'do', 'url', 'headers', 'seg'}:
        return None
    if params.get('seg') not in (None, '', '0', '1'):
        return None
    target = params.get('url', '')
    if not direct_media_url(target) or not urlsplit(target).path.lower().endswith(('.m3u8', '.m3u')):
        return None
    try:
        if urlsplit(target).hostname in ('localhost', '127.0.0.1', '::1'):
            return None
        _, headers = player_source({**document, 'url': target})
        raw = params.get('headers', '').strip()
        if raw:
            if len(raw) > 16 * 1024:
                return None
            if not raw.startswith('{'):
                raw = base64.b64decode(raw + '=' * (-len(raw) % 4), altchars=b'-_', validate=True).decode('utf-8')
            if raw.startswith('{'):
                embedded = json.loads(raw)
            else:
                # Legacy m3u8 proxy bundles use base64(Name:value;Name:value).
                embedded = {}
                for field in re.split(r';(?=[!#$%&\x27*+.^_`|~0-9A-Za-z-]+:)', raw):
                    name, sep, value = field.partition(':')
                    if not sep or not clean_headers({name: value.strip()}):
                        return None
                    embedded[name] = value.strip()
            if not isinstance(embedded, dict):
                return None
            headers = {name.lower(): value for name, value in [*clean_headers(embedded).items(), *headers.items()]}
        return stream_url(target).geturl(), headers
    except (ValueError, UnicodeError):
        return None


def bili_progressive_source(params, check_cancel):
    if (params.get('do') != 'bili' or params.get('type') != 'mpd' or
            not all(re.fullmatch(r'[1-9][0-9]{0,19}', params.get(key, '')) for key in ('aid', 'cid'))):
        return None
    headers = {'Referer': 'https://www.bilibili.com/',
               'User-Agent': 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 Chrome/126.0.0.0 Safari/537.36'}
    opener = build_opener(ProxyHandler({}), MediaRedirect())
    for quality in (64, 32, 16):
        check_cancel()
        query = urlencode(dict(avid=params['aid'], cid=params['cid'], qn=quality,
                               fnval=1, fnver=0, fourk=0, platform='html5'))
        try:
            request = Request('https://api.bilibili.com/x/player/playurl?' + query, headers=headers)
            with opener.open(request, timeout=5) as response:
                payload = json.loads(response.read(256 * 1024 + 1))
            data = payload.get('data') if isinstance(payload, dict) and payload.get('code') == 0 else None
            segments = data.get('durl') if isinstance(data, dict) else None
            # Never present a multi-part progressive response as a complete video.
            if not isinstance(segments, list) or len(segments) != 1 or not isinstance(segments[0], dict):
                continue
            target = stream_url(segments[0].get('url'))
            if target.scheme == 'https' and any(target.hostname.endswith('.' + domain)
                    for domain in ('bilivideo.com', 'bilivideo.cn', 'bilibili.com')):
                return target.geturl(), headers
        except (OSError, ValueError, RecursionError):
            continue
    return None


def playback_failure(document):
    """Classify source replies without exposing arbitrary upstream text or URLs."""
    if isinstance(document, dict):
        messages = [document[key][:512].lower() for key in ('errMsg', 'msg', 'message', 'error')
                    if isinstance(document.get(key), str)]
        parse = any(str(document.get(key, 0)).lower() in ('1', 'true') for key in ('parse', 'jx'))
    else:
        messages = [document[:512].lower()] if isinstance(document, str) else []
        parse = False
    url = playback_url(document)
    try:
        stream_url(url)
    except ValueError:
        if any(re.search(r'未(?:扫码|登录|登陆|授权)|请.{0,12}(?:扫码|登录|登陆|授权)|'
                         r'(?:登录|登陆|授权|会话).{0,8}(?:失效|过期)|'
                         r'\b(?:unauthori[sz]ed|login required|not logged in)\b', text) for text in messages):
            return AUTH_FAILURE
        if isinstance(url, str) and url.strip().lower().startswith('magnet:?'):
            return MAGNET_PLAYBACK
        if parse:
            return '这条线路需要网页嗅探或第三方解析，未取得媒体直链。请换一条线路。'
        if any(text.strip() for text in messages) and isinstance(document, dict):
            return '频道返回了播放错误，未提供媒体地址。'
        if url is None or (isinstance(url, str) and not url.strip()):
            return NO_MEDIA
        if unstarted_local_proxy(url):
            return LOCAL_PROXY_UNAVAILABLE
        return '频道返回的地址不是可用的 HTTP(S) 媒体地址。'
    if parse:
        return '这条线路需要网页嗅探或第三方解析，未取得媒体直链。请换一条线路。'
    return None


def player_source(document):
    if reason := playback_failure(document):
        if reason == AUTH_FAILURE:
            raise PlaybackAuthError(reason)
        if reason == MAGNET_PLAYBACK:
            raise MagnetPlaybackError(reason)
        raise ValueError(reason)
    url = stream_url(playback_url(document)).geturl()
    if not isinstance(document, dict):
        return url, {}
    headers = document.get('header') or document.get('headers') or {}
    if isinstance(headers, str):
        try:
            headers = json.loads(headers)
        except ValueError:
            raise ValueError('运行时返回了无效的播放请求头。') from None
    if not isinstance(headers, dict):
        raise ValueError('运行时返回了无效的播放请求头。')
    return url, clean_headers(headers)


def clean_headers(headers):
    omitted = {'host', 'connection', 'content-length', 'transfer-encoding', 'accept-encoding',
               'te', 'trailer', 'upgrade', 'range', 'expect'}
    return {key: value for key, value in headers.items()
            if isinstance(key, str) and re.fullmatch(r"[!#$%&'*+.^_`|~0-9A-Za-z-]+", key)
            and key.lower() not in omitted and not key.lower().startswith(('proxy-', 'sec-'))
            and isinstance(value, str) and all(32 <= ord(ch) <= 255 and ord(ch) != 127 for ch in value)}


def locate_potplayer(configured=None):
    names = ('PotPlayerMini64.exe', 'PotPlayerMini.exe')
    if configured:
        path = Path(configured)
        if path.is_file() and path.suffix.lower() == '.exe':
            return path
        raise ValueError('PotPlayer 路径无效，请在高级参数选择播放器 EXE。')
    if os.name == 'nt':
        import winreg
        for hive in (winreg.HKEY_CURRENT_USER, winreg.HKEY_LOCAL_MACHINE):
            for view in (winreg.KEY_WOW64_64KEY, winreg.KEY_WOW64_32KEY):
                for name in names:
                    try:
                        with winreg.OpenKey(hive, r'Software\Microsoft\Windows\CurrentVersion\App Paths' + '\\' + name,
                                            0, winreg.KEY_READ | view) as key:
                            value = Path(os.path.expandvars(winreg.QueryValue(key, None).strip('"')))
                            if value.is_file():
                                return value
                    except (OSError, ValueError):
                        pass
    for name in names:
        if path := shutil.which(name):
            return Path(path)
        for base in (os.getenv('ProgramW6432'), os.getenv('ProgramFiles'), os.getenv('ProgramFiles(x86)')):
            if base:
                for folder in ('DAUM/PotPlayer', 'PotPlayer'):
                    path = Path(base) / folder / name
                    if path.is_file():
                        return path
    raise ValueError('未找到 PotPlayer，请在高级参数选择 PotPlayerMini64.exe。')


def launch_potplayer(executable, url):
    url = stream_url(url).geturl()
    try:
        return subprocess.Popen([str(executable), url], cwd=executable.parent)
    except OSError:
        raise RuntimeError('PotPlayer 启动失败，请检查播放器路径。') from None


def origin(url):
    return _parts_origin(stream_url(url))


def _parts_origin(parts):
    return (parts.scheme, parts.hostname, parts.port or (443 if parts.scheme == 'https' else 80))


def media_headers_for_origin(headers, source_origin, target_origin):
    if source_origin == target_origin:
        return headers
    public = {name: value for name, value in headers.items()
              if name.lower() in ('user-agent', 'range', 'accept', 'accept-encoding')}
    for name, value in headers.items():
        if name.lower() != 'referer':
            continue
        try:
            parts = stream_url(value)
            # Never forward a private page path, signed query, or HTTPS referer to HTTP.
            if (parts.path in ('', '/') and '?' not in value and '#' not in value
                    and (parts.scheme != 'https' or target_origin[0] == 'https')):
                public[name] = value
        except ValueError:
            pass
    return public


class NoMediaRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


class MediaRedirect(HTTPRedirectHandler):
    def redirect_request(self, request, fp, code, message, headers, target):
        redirected = super().redirect_request(request, fp, code, message, headers, target)
        if redirected is not None:
            allowed = media_headers_for_origin(redirected.headers, origin(request.full_url), origin(target))
            for name in tuple(redirected.headers):
                if name not in allowed:
                    redirected.remove_header(name)
            redirected.method = request.get_method()
        return redirected


def png_segment_ts_offset(data):
    """Some HLS segments contain a PNG prefix before the MPEG-TS packets."""
    if not data.startswith(b'\x89PNG\r\n\x1a\n'):
        return None
    offset = data.find(b'G', 8)
    while 0 <= offset <= len(data) - 188 * 5:
        if all(data[i] == 0x47 and not data[i + 1] & 0x80 and data[i + 3] & 0x30
               for i in range(offset, offset + 188 * 5, 188)):
            return offset
        offset = data.find(b'G', offset + 1)
    return None


def media_prefix(prefix):
    return (prefix.removeprefix(b'\xef\xbb\xbf').startswith(b'#EXTM3U') or
            prefix[4:8] in (b'ftyp', b'styp', b'moof') or prefix.startswith((b'FLV', b'\x1aE\xdf\xa3')) or
            (len(prefix) > 188 and prefix[0] == prefix[188] == 0x47))


def validated_media_source(url, headers):
    try:
        parts = stream_url(url)
        if parts.hostname in ('localhost', '127.0.0.1', '::1'):
            return None
        if any(parts.hostname == domain or parts.hostname.endswith('.' + domain)
               for _, _, domains in PROVIDERS.values() for domain in domains):
            return None
        opener = build_opener(ProxyHandler({}), MediaRedirect())
        request_headers = {**headers, 'Accept-Encoding': 'identity'}
        if not parts.path.lower().endswith(('.m3u8', '.m3u')):
            request_headers['Range'] = 'bytes=0-511'
        with opener.open(Request(parts.geturl(), headers=request_headers), timeout=4) as response:
            if media_prefix(response.read(512)):
                return parts.geturl(), headers
    except (OSError, HTTPException, ValueError):
        pass
    return None


def external_media_host(host):
    host = host.rstrip('.')
    try:
        return ipaddress.ip_address(host).is_global
    except ValueError:
        return ('.' in host and not host.endswith(('.localhost', '.local', '.internal'))
                and not re.fullmatch(r'(?:[0-9]+|0x[0-9a-f]+)(?:\.(?:[0-9]+|0x[0-9a-f]+))*', host, re.I))


def web_playback_url(value):
    """Keep isolated page discovery away from local services and cloud providers."""
    try:
        parts = stream_url(value)
    except ValueError:
        return None
    host = parts.hostname.rstrip('.')
    if not external_media_host(host):
        return None
    if any(host == domain or host.endswith('.' + domain)
           for _, _, domains in PROVIDERS.values() for domain in domains):
        return None
    return parts.geturl()


def webpage_playback_source(document, check_cancel):
    """Detect a Spider-supplied playback page's HTTP media without opening a window."""
    if (not isinstance(document, dict) or str(document.get('parse')).lower() not in ('1', 'true')
            or str(document.get('jx', 0)).lower() not in ('0', 'false')
            or any(document.get(key) for key in ('errMsg', 'msg', 'message', 'error'))
            or str(document.get('code')) in ('401', '403')):
        return None
    url = web_playback_url(playback_url(document))
    if not url:
        return None
    _, raw_headers = player_source({**document, 'parse': 0, 'jx': 0})
    headers = {key.lower(): value for key, value in raw_headers.items()}
    try:
        from playwright.sync_api import Error, sync_playwright
    except ImportError:
        return None

    with sync_playwright() as playwright:
        for channel in ('msedge', 'chrome', None):
            check_cancel()
            try:
                browser = playwright.chromium.launch(channel=channel, headless=True, chromium_sandbox=True, timeout=4000)
                break
            except Error:
                continue
        else:
            return None
        try:
            options = {'accept_downloads': False, 'service_workers': 'block'}
            if 'user-agent' in headers:
                options['user_agent'] = headers['user-agent']
            context = browser.new_context(**options)
            context.route('**/*', lambda route: route.continue_() if web_playback_url(route.request.url) else route.abort())
            page = context.new_page()
            pending = []

            def observe(response):
                if not 200 <= response.status < 300 or response.request.resource_type not in ('media', 'fetch', 'xhr'):
                    return
                candidate = web_playback_url(response.url)
                if not candidate:
                    return
                suffix = Path(urlsplit(candidate).path).suffix.lower()
                mime = response.headers.get('content-type', '').split(';', 1)[0].strip().lower()
                if (suffix in ('.m3u8', '.m3u', '.mp4', '.flv', '.webm') or mime in
                        ('application/vnd.apple.mpegurl', 'application/x-mpegurl', 'video/mp4', 'video/webm', 'video/x-flv')):
                    pending.append(response.request)

            page.on('response', observe)
            deadline = time.monotonic() + 12
            try:
                page.goto(url, wait_until='commit', timeout=6000, referer=headers.get('referer'))
            except Error:
                return None
            checked = set()
            while time.monotonic() < deadline and len(checked) < 4:
                check_cancel()
                if not pending:
                    page.wait_for_timeout(100)
                    continue
                request = pending.pop(0)
                while request.redirected_from:
                    request = request.redirected_from
                if not web_playback_url(request.url) or request.url in checked:
                    continue
                checked.add(request.url)
                media_headers = {key: value for key, value in request.all_headers().items()
                                 if key in ('accept', 'origin', 'referer', 'user-agent')}
                if result := validated_media_source(request.url, clean_headers(media_headers)):
                    check_cancel()
                    return result
        except Error:
            return None
        finally:
            browser.close()
    return None


@dataclass
class InitConfig:
    payload: bytes
    reads: int = 0


class NativeProxyFailure(ValueError):
    def __init__(self, response):
        super().__init__('Spider 播放代理返回失败。')
        self.category = {
            'Spider proxy CPU limit exceeded.': 'native_proxy_cpu_limit',
            'Spider proxy instruction limit exceeded.': 'native_proxy_instruction_limit',
            'Spider proxy payload entry unavailable.': 'native_proxy_missing_entry',
        }.get(response if isinstance(response, str) else '', 'native_proxy_failed')


class PlaybackRelay:
    # Legacy CatVod carriers scan ports starting at 9978.
    NATIVE_PROBE_PORT = 9978
    NATIVE_PROBE_PORTS = (NATIVE_PROBE_PORT, 8964)
    LIMIT = 8192
    PLAYLIST_LIMIT = 4 * 1024 * 1024
    RESPONSE_HEADERS = ('Content-Type', 'Content-Length', 'Content-Range', 'Accept-Ranges', 'Content-Encoding')

    def __init__(self, cloud_cookies=(), *, workers=1):
        self.prefetch_count = max(0, min(workers - 1, 2))
        self.prefetch_pool = ThreadPoolExecutor(self.prefetch_count) if self.prefetch_count else None
        self.prefetched = {}
        self.entry_warmup = None
        self.vod_manifest = None
        self.lock = threading.Lock()
        self.routes = {}
        self.reverse = {}
        self.init_configs = {}
        self.resources = ExitStack()
        self.session = None
        self.session_lock = threading.Lock()
        self.native_range_miss_lock = threading.Lock()
        self.native_ranges = OrderedDict()
        self.native_range_bytes = 0
        self.cloud_cookies = cloud_cookies
        self.keep_reference = False
        self.closed = False
        self.opener = build_opener(ProxyHandler({}), MediaRedirect())
        self.scoped_opener = build_opener(ProxyHandler({}), NoMediaRedirect())
        relay = self

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):
                relay.serve(self, False)

            def do_HEAD(self):
                relay.serve(self, True)

            def log_message(self, *_):
                pass

        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.port = self.server.server_port
        self.server.timeout = 1
        self.thread = threading.Thread(target=self.server.serve_forever, kwargs={'poll_interval': .15}, daemon=True)
        self.thread.start()

    def rewrite_native_proxy(self, url):
        parts = stream_url(url)
        if (parts.scheme == 'http' and parts.hostname in ('127.0.0.1', 'localhost')
                and parts.port in self.NATIVE_PROBE_PORTS and parts.path == '/proxy'):
            return parts._replace(netloc=f'127.0.0.1:{self.port}').geturl()
        return url

    def is_native(self, url):
        parts = stream_url(url)
        return (parts.scheme == 'http' and parts.hostname in ('127.0.0.1', 'localhost')
                and parts.port == self.port and parts.path == '/proxy')

    @staticmethod
    def proxy_action(url):
        fields = parse_qsl(urlsplit(url).query, keep_blank_values=True, max_num_fields=100)
        actions = [value for key, value in fields if key == 'do']
        return actions[0] if len(actions) == 1 else None

    def register(self, url, headers, *, scope=None, png_segment=False):
        parts = stream_url(url)
        suffix = Path(parts.path).suffix.lower()
        if not suffix and self.is_native(url):
            try:
                params = dict(parse_qsl(parts.query, max_num_fields=100))
                if params.get('type') == 'mpd':
                    suffix = '.mpd'
            except ValueError:
                pass
        return self._register_parts(parts, headers, scope, png_segment, suffix)

    def _register_parts(self, parts, headers, scope, png_segment, suffix, *, native_segment=False):
        url = parts.geturl()
        validate = getattr(scope, 'native_segment', scope) if native_segment else scope
        if validate is not None and not validate(url):
            raise ValueError('媒体地址超出允许的播放域。')
        key = (url, tuple(headers.items()), scope, png_segment)
        with self.lock:
            if key not in self.reverse:
                if len(self.routes) >= self.LIMIT:
                    raise ValueError('播放列表条目过多。')
                suffix = '.ts' if png_segment else suffix
                name = '/stream/' + secrets.token_urlsafe(24) + (suffix if re.fullmatch(r'\.[a-z0-9]{1,8}', suffix) else '')
                self.reverse[key] = name
                self.routes[name] = (url, headers, scope, png_segment)
            return f'http://127.0.0.1:{self.port}{self.reverse[key]}'

    def register_init_config(self, fields):
        path = '/init-config/' + secrets.token_urlsafe(32)
        with self.lock:
            self.init_configs[path] = InitConfig(json.dumps(fields).encode('utf-8'))
        return f'http://127.0.0.1:{self.port}{path}'

    def revoke_init_config(self, url):
        with self.lock:
            config = self.init_configs.pop(urlsplit(url).path, None)
            return config.reads if config else 0

    def playlist(self, text, base, credentials, credentials_origin, scope=None):
        plain_segments = '#EXTINF:' in text and not any(
            tag in text for tag in ('#EXT-X-KEY:', '#EXT-X-BYTERANGE:', '#EXT-X-MAP:'))

        header_sets = {credentials_origin: credentials}
        native_parent = self.is_native(base)
        action = self.proxy_action(base) if native_parent else None

        def rebase(value, segment=False, *, media=False):
            target = urljoin(base, value)
            try:
                parts = stream_url(target)
            except ValueError:
                if scope is not None:
                    raise
                return value
            # A native master may link to another playlist via the Spider's
            # original probe port. Never send that request to a local service.
            if parts.hostname in ('127.0.0.1', 'localhost'):
                if native_parent:
                    target = self.rewrite_native_proxy(target)
                    if not (self.is_native(target) and action and self.proxy_action(target) == action):
                        raise ValueError('原生代理子地址与父清单不匹配。')
                    parts = stream_url(target)
                elif self.is_native(target):
                    raise ValueError('外部清单不得调用原生代理。')
            suffix = Path(parts.path).suffix.lower()
            destination = _parts_origin(parts)
            if destination not in header_sets:
                header_sets[destination] = media_headers_for_origin(credentials, credentials_origin, destination)
            return self._register_parts(parts, header_sets[destination], scope,
                                        segment and suffix in ('', '.png'), suffix,
                                        native_segment=native_parent and media)

        media_playlist = '#EXTINF:' in text

        def line(value):
            if value.startswith('#'):
                if 'URI="' not in value:
                    return value
                if native_parent and getattr(scope, 'probe_only', False) and value.startswith('#EXT-X-KEY:'):
                    # Keep METHOD for the probe. Do not register a key retrieval route.
                    return re.sub(r'\bURI="[^"]*"', 'URI=""', value)
                return re.sub(r'\bURI="([^"]+)"', lambda m: f'URI="{rebase(m[1])}"', value)
            return rebase(value.strip(), plain_segments, media=media_playlist) if value.strip() else value

        return ('\n'.join(map(line, text.splitlines())) + '\n').encode('utf-8')

    def dash_segment_base(self, data, base, credentials, credentials_origin, scope):
        """Relay single-file audio/video representations without changing byte ranges."""
        if b'<!' in data or b'\0' in data:
            return data
        try:
            root = ET.fromstring(data)
        except ET.ParseError:
            return data
        ns = '{urn:mpeg:dash:schema:mpd:2011}'
        if root.tag != ns + 'MPD':
            return data
        parents = {child: node for node in root.iter() for child in node}
        changed = False
        for rep in root.iter(ns + 'Representation'):
            chain = [rep]
            while chain[-1] in parents:
                chain.append(parents[chain[-1]])
            if any(node.find(ns + 'SegmentTemplate') is not None or node.find(ns + 'SegmentList') is not None
                   for node in chain):
                continue
            if not any(node.find(ns + 'SegmentBase') is not None for node in chain):
                continue
            # Only handle absolute representation BaseURLs. Relative paths, alternate
            # initialization URLs and template substitutions keep their original semantics.
            if any(any(field.get('sourceURL') for field in segment.iter())
                   for node in chain for segment in node.findall(ns + 'SegmentBase')):
                continue
            for child in rep.findall(ns + 'BaseURL'):
                try:
                    parts = stream_url((child.text or '').strip())
                except ValueError:
                    continue
                if _parts_origin(parts) == origin(base) and self.is_native(base):
                    continue
                host = parts.hostname
                try:
                    if not ipaddress.ip_address(host).is_global:
                        continue
                except ValueError:
                    if '.' not in host or host.rstrip('.').endswith(('.localhost', '.local')):
                        continue
                destination = _parts_origin(parts)
                child.text = self._register_parts(parts, media_headers_for_origin(credentials, credentials_origin,
                                                 destination), scope, False, Path(parts.path).suffix.lower())
                changed = True
        return ET.tostring(root, encoding='utf-8', xml_declaration=True) if changed else data

    @staticmethod
    def cacheable_response(fields):
        directives = fields.get('cache-control', '').lower()
        return not any(x in directives for x in ('no-store', 'no-cache', 'max-age', 'must-revalidate')) and not (
            fields.get('expires') or fields.get('set-cookie'))

    def warm_entry(self, local_url):
        # Overlap the selected manifest GET with opening the external player.
        # Prepare plain VOD segments on the same bounded pool.
        key = urlsplit(local_url).path
        with self.lock:
            route = self.routes.get(key)
            if (not self.prefetch_pool or self.closed or self.entry_warmup or not route or route[2]
                    or self.is_native(route[0]) or not urlsplit(route[0]).path.lower().endswith(('.m3u8', '.m3u'))):
                return
            self.entry_warmup = (key, self.prefetch_pool.submit(self.fetch_entry, key, route))

    def fetch_entry(self, key, route):
        url, credentials, scope, _ = route
        status, fields, body, final_url = self.remote_response(url, credentials, '', False, scope)
        with body:
            if status != 200 or fields.get('content-encoding', 'identity').lower() != 'identity':
                return None
            data = body.read(self.PLAYLIST_LIMIT + 1)
            if len(data) <= self.PLAYLIST_LIMIT and data.removeprefix(b'\xef\xbb\xbf').startswith(b'#EXTM3U'):
                arrived = time.monotonic()
                if self.cacheable_response(fields) and b'#EXT-X-ENDLIST' in data.splitlines():
                    rewritten = self.playlist(data.decode('utf-8-sig'), final_url, credentials, origin(url), scope)
                    self.remember_vod(key, rewritten)
                return arrived, fields, data, final_url

    def take_entry(self, key, head, range_header):
        if head or range_header:
            return None
        with self.lock:
            pending = self.entry_warmup
            if not pending or pending[0] != key:
                return None
            self.entry_warmup = None
        try:
            # Let an almost-complete speculative GET satisfy the first player GET.
            # Never hold playback behind a stalled prefetch.
            result = pending[1].result(timeout=.25)
        except (OSError, ValueError, RuntimeError, HTTPException):
            return None
        if result:
            arrived, fields, data, final_url = result
            if time.monotonic() - arrived < 3 or (time.monotonic() - arrived < 15 and b'#EXT-X-ENDLIST' in data.splitlines()):
                return 200, fields, io.BytesIO(data), final_url

    def prefetch_segment(self, route):
        url, headers, scope, _ = route
        status, fields, body, final_url = self.remote_response(url, headers, '', False, scope)
        with body:
            size = fields.get('content-length', '')
            if not self.cacheable_response(fields) or status != 200 or not size.isdigit() or not 0 < int(size) <= 4 * 1024 * 1024:
                return None
            data = body.read(int(size))
            if len(data) == int(size):
                return time.monotonic(), status, fields, data, final_url

    def remember_vod(self, path, data):
        if b'#EXT-X-ENDLIST' not in data.splitlines() or len(data) > self.PLAYLIST_LIMIT:
            return
        with self.lock:
            if self.closed:
                return
            self.vod_manifest = (path, time.monotonic(), data)
            if not self.prefetch_pool or self.prefetched or any(tag in data for tag in (
                    b'#EXT-X-KEY:', b'#EXT-X-BYTERANGE:', b'#EXT-X-MAP:', b'#EXT-X-START:')):
                return
            for line in data.splitlines():
                if not line or line.startswith(b'#'):
                    continue
                key = urlsplit(line.decode()).path
                route = self.routes.get(key)
                if not route or route[2] is not None or self.is_native(route[0]) or not (
                        route[3] or urlsplit(route[0]).path.lower().endswith('.ts')):
                    break
                if key not in self.prefetched:
                    self.prefetched[key] = self.prefetch_pool.submit(self.prefetch_segment, route)
                if len(self.prefetched) == self.prefetch_count:
                    break

    def ready_segment(self, path, range_header, head):
        if head or range_header not in ('', 'bytes=0-'):
            return None
        with self.lock:
            future = self.prefetched.get(path)
            manifest = self.vod_manifest
        if not manifest or time.monotonic() - manifest[1] >= 30 or not future or not future.done():
            return None
        try:
            result = future.result()
        except (OSError, ValueError, RuntimeError, HTTPException):
            return None
        if result:
            downloaded, status, fields, data, final_url = result
            if time.monotonic() - downloaded >= 30:
                return None
            return status, fields.copy(), io.BytesIO(data), final_url

    def native_response(self, url, range_header=""):
        # Generic JAR proxies accept explicit spans. The DLL media route also
        # accepts suffixes and enforces its own per-response byte limit.
        match = re.fullmatch(r"bytes=([0-9]{1,19})-([0-9]{1,19})", range_header)
        with self.session_lock:
            if self.closed or not self.session:
                raise ValueError('Spider 播放代理已结束。')
            params = dict(parse_qsl(urlsplit(url).query, keep_blank_values=True, max_num_fields=100))
            if params.get('do') == '__tvbox_media':
                params.pop('Range', None)
                if match or re.fullmatch(r'bytes=-[0-9]{1,19}', range_header):
                    params['Range'] = range_header
            elif match:
                first, last = map(int, match.groups())
                if last < 2**63 and 0 <= last - first < 64 * 1024 * 1024:
                    params['Range'] = f'bytes={first}-{last}'
            ok, response = self.session.call('__playback_proxy__', [params], self.timeout)
        if not ok:
            raise NativeProxyFailure(response)
        headers = {key.lower(): str(value) for key, value in response['headers'].items()}
        if response['mime']:
            headers['content-type'] = response['mime']
        body = base64.b64decode(response['body'])
        headers['content-length'] = str(len(body))
        return response['status'], headers, io.BytesIO(body), url

    NATIVE_RANGE_CHUNK = 256 * 1024
    NATIVE_RANGE_CACHE_BYTES = 8 * 1024 * 1024
    NATIVE_RANGE_CACHE_ENTRIES = 64
    NATIVE_RANGE_CACHE_TTL = 30

    @staticmethod
    def checked_native_range(status, headers, body, start, requested_end, total=None):
        match = re.fullmatch(r'bytes ([0-9]{1,19})-([0-9]{1,19})/([0-9]{1,19})',
                             headers.get('content-range', ''))
        if status != 206 or not match or headers.get('content-encoding', 'identity').lower() != 'identity':
            raise ValueError('Spider 没有返回可连续读取的范围。')
        first, last, length = map(int, match.groups())
        if (first != start or not first <= last == min(requested_end, length - 1) or length >= 2**63
                or body.getbuffer().nbytes != last - first + 1 or (total is not None and total != length)):
            raise ValueError('Spider 返回的媒体范围不匹配。')
        return last, length

    def cached_native_range(self, route, url, start, end, *, total=None, validator=None):
        key = (route, url, start, end)

        def lookup():
            with self.lock:
                if self.closed:
                    raise ValueError('Spider 播放代理已结束。')
                entry = self.native_ranges.get(key)
                if entry is None:
                    return None
                stored_at, fields, data, final_url = entry
                if (time.monotonic() - stored_at >= self.NATIVE_RANGE_CACHE_TTL
                        or (total is not None and not fields['content-range'].endswith(f'/{total}'))
                        or (validator and (fields.get('etag') or fields.get('last-modified')) != validator)):
                    del self.native_ranges[key]
                    self.native_range_bytes -= len(data)
                    return None
                self.native_ranges.move_to_end(key)
                return 206, fields.copy(), io.BytesIO(data), final_url

        if cached := lookup():
            return cached
        # The native session already serializes calls. Recheck after another reader
        # finishes its miss, while letting unrelated cache hits proceed immediately.
        with self.native_range_miss_lock:
            if cached := lookup():
                return cached
            status, fields, body, final_url = self.native_response(url, f'bytes={start}-{end}')
            try:
                self.checked_native_range(status, fields, body, start, end, total)
            except ValueError:
                return status, fields, body, final_url
            if validator and (fields.get('etag') or fields.get('last-modified')) != validator:
                return status, fields, body, final_url
            data = body.getvalue()
            with self.lock:
                if not self.closed and len(data) <= self.NATIVE_RANGE_CACHE_BYTES:
                    self.native_ranges[key] = (time.monotonic(), fields.copy(), data, final_url)
                    self.native_range_bytes += len(data)
                    while (len(self.native_ranges) > self.NATIVE_RANGE_CACHE_ENTRIES
                           or self.native_range_bytes > self.NATIVE_RANGE_CACHE_BYTES):
                        _, (_, _, evicted, _) = self.native_ranges.popitem(last=False)
                        self.native_range_bytes -= len(evicted)
            return status, fields, body, final_url

    @contextmanager
    def native_open_range(self, url, start, head, *, route=None, implicit=False):
        requested_end = min(start + self.NATIVE_RANGE_CHUNK - 1, 2**63 - 1)
        status, headers, first, final_url = self.cached_native_range(route, url, start, requested_end)
        with first:
            if status != 206:
                yield status, headers, first, final_url, None
                return
            try:
                last, total = self.checked_native_range(status, headers, first, start, requested_end)
            except ValueError:
                if not implicit:
                    raise
                status, headers, fallback, final_url = self.native_response(url)
                with fallback:
                    yield status, headers, fallback, final_url, None
                return
            headers = {**headers, 'content-range': f'bytes {start}-{total - 1}/{total}',
                       'content-length': str(total - start), 'accept-ranges': 'bytes'}
            if implicit:
                status = 200
                headers.pop('content-range', None)
            validator = headers.get('etag') or headers.get('last-modified')

            def tail():
                offset = last + 1
                while offset < total and not self.closed:
                    end = min(offset + self.NATIVE_RANGE_CHUNK - 1, total - 1)
                    status, fields, part, _ = self.cached_native_range(
                        route, url, offset, end, total=total, validator=validator)
                    with part:
                        last_byte, _ = self.checked_native_range(status, fields, part, offset, end, total)
                        if validator and (fields.get('etag') or fields.get('last-modified')) != validator:
                            raise ValueError('Spider 的媒体文件已变化。')
                        while chunk := part.read(128 * 1024):
                            yield chunk
                        offset = last_byte + 1

            yield status, headers, first, final_url, tail() if not head else None

    def remote_response(self, url, headers, range_header, head, scope=None):
        outgoing = {**headers, 'Accept-Encoding': 'identity'}
        cookie_key = next((name for name in outgoing if name.lower() == 'cookie'), 'Cookie')
        existing = outgoing.get(cookie_key, '')
        if scope is None and (cloud := playback_cookie_header(self.cloud_cookies, url, existing)):
            outgoing[cookie_key] = '; '.join(filter(None, (existing, cloud)))
        request = Request(url, headers=outgoing, method='HEAD' if head else 'GET')
        if range_header and re.fullmatch(r'bytes=(?:\d+-\d*|-\d+)(?:,\s*(?:\d+-\d*|-\d+))*', range_header):
            request.add_header('Range', range_header)
        try:
            opener = self.opener if scope is None else getattr(scope, 'opener', self.scoped_opener)
            response = opener.open(request, timeout=20)
        except HTTPError as error:
            response = error
        return response.code, {key.lower(): value for key, value in response.headers.items()}, response, response.url

    def serve(self, handler, head):
        if handler.headers.get('Host') != f'127.0.0.1:{self.port}' or handler.headers.get('Origin'):
            handler.send_error(403)
            return
        if handler.path.startswith('/init-config/'):
            if (head or handler.headers.get('Referer')
                    or any(name.lower().startswith('sec-fetch-') for name in handler.headers)):
                handler.send_error(404)
                return
            with self.lock:
                config = self.init_configs.get(handler.path)
                if config:
                    config.reads += 1
            if not config:
                handler.send_error(404)
                return
            payload = config.payload
            handler.send_response(200)
            handler.send_header('Content-Type', 'application/json')
            handler.send_header('Cache-Control', 'no-store')
            handler.send_header('Content-Length', str(len(payload)))
            handler.end_headers()
            try:
                handler.wfile.write(payload)
            except OSError:
                pass
            return
        route = self.routes.get(handler.path)
        if route is None:
            handler.send_error(404)
            return
        url, credentials, scope, png_segment = route
        committed = False
        try:
            local = self.is_native(url)
            range_header = handler.headers.get('Range', '')
            if urlsplit(url).path.lower().endswith(('.m3u8', '.m3u')):
                range_header = ''
            with self.lock:
                saved = self.vod_manifest
            if saved and saved[0] == handler.path and time.monotonic() - saved[1] < 30 and not range_header:
                handler.send_response(200)
                handler.send_header('Content-Type', 'application/vnd.apple.mpegurl')
                handler.send_header('Content-Length', str(len(saved[2])))
                handler.send_header('Cache-Control', 'no-store')
                handler.end_headers()
                if not head:
                    handler.wfile.write(saved[2])
                return
            with ExitStack() as response_stack:
                remaining = None
                open_range = re.fullmatch(r'bytes=([0-9]{1,19})-', range_header) if local else None
                cached = (self.take_entry(handler.path, head, range_header) or
                          self.ready_segment(handler.path, range_header, head))
                if cached:
                    status, headers, body, final_url = cached
                elif open_range and (first_byte := int(open_range[1])) < 2**63:
                    status, headers, body, final_url, remaining = response_stack.enter_context(
                        self.native_open_range(url, first_byte, head, route=handler.path))
                elif local and not range_header and not urlsplit(handler.path).path.endswith(('.m3u8', '.m3u', '.mpd')):
                    status, headers, body, final_url, remaining = response_stack.enter_context(
                        self.native_open_range(url, 0, head, route=handler.path, implicit=True))
                elif local:
                    status, headers, body, final_url = self.native_response(url, range_header)
                else:
                    status, headers, body, final_url = self.remote_response(
                        url, credentials, '' if png_segment else range_header, head and not png_segment, scope)
                response_stack.enter_context(body)
                if (local and status == 416 and self.proxy_action(url) == '__tvbox_media'
                        and re.fullmatch(r'bytes [*]/[0-9]{1,19}', headers.get('content-range', ''))):
                    handler.send_response(416)
                    handler.send_header('Content-Range', headers['content-range'])
                    handler.send_header('Content-Length', '0')
                    handler.end_headers()
                    return
                if status < 200 or status >= 400 or (scope is not None and status >= 300):
                    handler.send_error(status if 400 <= status <= 599 else 502)
                    return
                if local and status in (301, 302, 303, 307, 308) and headers.get('location'):
                    target = urljoin(url, headers['location'])
                    relay_url = self.register(target, media_headers_for_origin(credentials, origin(url), origin(target)))
                    handler.send_response(status)
                    handler.send_header('Location', relay_url)
                    handler.end_headers()
                    return
                is_playlist = (urlsplit(final_url).path.lower().endswith(('.m3u8', '.m3u')) or
                               'mpegurl' in headers.get('content-type', '').lower())
                prefix = b''
                if png_segment and status == 200 and headers.get('content-encoding', 'identity').lower() == 'identity':
                    # Seek across HLS segments. Serve the full transformed segment with its own length.
                    prefix = body.read(8192)
                    offset = png_segment_ts_offset(prefix)
                    if offset is not None:
                        prefix = prefix[offset:]
                        headers['content-type'] = 'video/mp2t'
                        headers.pop('accept-ranges', None)
                        length = headers.pop('content-length', '')
                        if length.isdigit() and int(length) >= offset:
                            headers['content-length'] = str(int(length) - offset)
                elif (not is_playlist and not head and headers.get('content-encoding', 'identity').lower() == 'identity'
                        and (status == 200 or headers.get('content-range', '').lower().startswith('bytes 0-'))):
                    # Some servers return an extensionless HLS manifest as octet-stream.
                    prefix = body.read(10)
                    is_playlist = prefix.removeprefix(b'\xef\xbb\xbf')[:7] == b'#EXTM3U'
                if is_playlist and not local and not head and status == 206 and range_header:
                    # An extensionless manifest can only be recognized after receiving its MIME type.
                    body.close()
                    status, headers, body, final_url = self.remote_response(url, credentials, '', False, scope)
                    response_stack.enter_context(body)
                    prefix = b''
                    if status != 200:
                        handler.send_error(status if 400 <= status <= 599 else 502)
                        return
                if not head and status == 200 and is_playlist and remaining is None:
                    data = prefix + body.read(self.PLAYLIST_LIMIT + 1 - len(prefix))
                    if len(data) > self.PLAYLIST_LIMIT:
                        raise ValueError('播放列表过大。')
                    text = data.decode('utf-8-sig')
                    if not text.startswith('#EXTM3U') or text.splitlines()[0] != '#EXTM3U':
                        handler.send_error(502)
                        return
                    data = self.playlist(text, final_url, credentials, origin(url), scope)
                    if not local and scope is None and self.cacheable_response(headers):
                        self.remember_vod(handler.path, data)
                    body = io.BytesIO(data)
                    prefix = b''
                    headers = {'content-type': 'application/vnd.apple.mpegurl', 'content-length': str(len(data))}
                if (not head and not is_playlist and status == 200 and
                        headers.get('content-type', '').partition(';')[0].strip().lower() == 'application/dash+xml' and
                        headers.get('content-encoding', 'identity').lower() == 'identity'):
                    data = prefix + body.read(self.PLAYLIST_LIMIT + 1 - len(prefix))
                    if len(data) > self.PLAYLIST_LIMIT:
                        raise ValueError('DASH 播放列表过大。')
                    data = self.dash_segment_base(data, final_url, credentials, origin(url), scope)
                    body = io.BytesIO(data)
                    prefix = b''
                    headers = {'content-type': 'application/dash+xml', 'content-length': str(len(data))}
                handler.send_response(status)
                for name in self.RESPONSE_HEADERS:
                    value = headers.get(name.lower())
                    if value and all(32 <= ord(char) <= 126 for char in value):
                        if not (head and is_playlist and name == 'Content-Length'):
                            handler.send_header(name, value)
                handler.send_header('Cache-Control', 'no-store')
                handler.end_headers()
                committed = True
                if not head:
                    if prefix:
                        handler.wfile.write(prefix)
                    # Forward available network bytes without waiting to fill a 128 KiB buffer.
                    read = getattr(body, 'read1', body.read)
                    while chunk := read(128 * 1024):
                        handler.wfile.write(chunk)
                    if remaining is not None:
                        with closing(remaining):
                            for chunk in remaining:
                                handler.wfile.write(chunk)
        except AnalysisCancelled:
            return
        except (OSError, ValueError, RuntimeError, EOFError) as error:
            if isinstance(error, NativeProxyFailure) and getattr(scope, 'probe_only', False):
                scope.failure = error.category
            if not committed:
                try:
                    handler.send_error(502)
                except OSError:
                    pass

    def close(self):
        if self.closed:
            return
        self.closed = True
        with self.lock:
            self.init_configs.clear()
            self.native_ranges.clear()
            self.native_range_bytes = 0
            self.vod_manifest = None
            self.prefetched.clear()
            self.entry_warmup = None
            if self.prefetch_pool:
                self.prefetch_pool.shutdown(wait=False, cancel_futures=True)
        self.server.shutdown()
        self.server.server_close()
        with self.session_lock:
            self.resources.close()
