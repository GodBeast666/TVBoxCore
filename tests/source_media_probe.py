"""Bounded, read-only media checks shared by the CLI and the playback audit."""

import hashlib
import re
import xml.etree.ElementTree as ET
from contextlib import closing, nullcontext
from http.client import HTTPException
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import ProxyHandler, Request, build_opener

from source_cloud_transfer import NoRedirect, quark_original_url
from source_playback import (MediaRedirect, PlaybackRelay, media_prefix, player_source,
                             png_segment_ts_offset, stream_url, web_playback_url)
from source_uc_throughput import probe_range


def probe_dash_tracks(relay, manifest, check_cancel):
    """Verify bounded initialization and index ranges only on registered relay routes."""
    if b'<!' in manifest or b'\0' in manifest:
        return []
    try:
        root = ET.fromstring(manifest)
    except ET.ParseError:
        return []
    ns = '{urn:mpeg:dash:schema:mpd:2011}'
    if root.tag != ns + 'MPD':
        return []
    local = f'127.0.0.1:{relay.port}'
    tracks = []
    opener = build_opener(ProxyHandler({}), NoRedirect())
    for kind in ('video', 'audio'):
        for adap in root.iter(ns + 'AdaptationSet'):
            candidate = None
            for rep in adap.findall(ns + 'Representation'):
                media_type = rep.get('mimeType') or adap.get('mimeType') or adap.get('contentType') or ''
                if media_type.partition('/')[0] != kind:
                    continue
                segment = rep.find(ns + 'SegmentBase')
                if segment is None:
                    segment = adap.find(ns + 'SegmentBase')
                if segment is None:
                    continue
                initialization = segment.find(ns + 'Initialization')
                if initialization is None:
                    continue
                for base in rep.findall(ns + 'BaseURL'):
                    url = (base.text or '').strip()
                    parts = urlsplit(url)
                    if parts.scheme == 'http' and parts.netloc == local and parts.path in relay.routes:
                        candidate = (url, initialization.get('range'), segment.get('indexRange'))
                        break
                if candidate:
                    break
            if not candidate:
                continue
            url, first, index = candidate
            for phase, interval, boxes in (('init', first, (b'ftyp', b'moov')), ('index', index, (b'sidx',))):
                match = re.fullmatch(r'([0-9]{1,14})-([0-9]{1,14})', interval or '')
                if not match:
                    continue
                start, end = map(int, match.groups())
                size = end - start + 1
                if not 8 <= size <= 64 * 1024:
                    continue
                check_cancel()
                try:
                    with opener.open(Request(url, headers={'Range': f'bytes={start}-{end}'}), timeout=12) as result:
                        data = result.read(size + 1)
                        verified = (result.status == 206 and len(data) == size and
                                    re.fullmatch(rf'bytes {start}-{end}/[0-9]+', result.headers.get('Content-Range','')) and
                                    data[4:8] in boxes)
                        tracks.append(dict(kind=kind, phase=phase, http=result.status, bytes=len(data),
                                           verified=bool(verified)))
                except HTTPError as error:
                    tracks.append(dict(kind=kind, phase=phase, http=error.code, verified=False))
                    error.close()
            break
    return tracks


def probe_media(relay, url, headers, check_cancel, *, seek=False, scope=None):
    if scope is None:
        url = relay.register(url, headers)
        opener = build_opener(ProxyHandler({}))
    else:
        url = relay.register(url, headers, scope=scope)
        opener = build_opener(ProxyHandler({}), NoRedirect())
    steps = []
    used_manifest = False
    key_declared = False
    initial_total = None
    for _ in range(5):
        check_cancel()
        timeout = 12
        if scope is not None and getattr(relay, 'session', None) is not None:
            route = relay.routes.get(urlsplit(url).path)
            if route and relay.is_native(route[0]):
                # Allow the worker to finish its own deadline and return a response.
                timeout = max(timeout, relay.timeout + 2)
        try:
            with opener.open(Request(url, headers={'Range': 'bytes=0-65535'}), timeout=timeout) as response:
                mime = response.headers.get_content_type()
                data = response.read(64 * 1024)
                steps.append({'http': response.status, 'mime': mime, 'bytes': len(data)})
                content_range = response.headers.get('Content-Range', '')
                if response.status == 206 and (match := re.fullmatch(r'bytes 0-([0-9]{1,5})/([1-9][0-9]{0,19})', content_range)):
                    if int(match[1]) + 1 == len(data) and int(match[2]) > int(match[1]):
                        initial_total = int(match[2])
        except HTTPError as error:
            steps.append({'http': error.code})
            error.close()
            return 'media_http_error', steps
        except TimeoutError:
            return 'media_timeout', steps
        prefix = data.removeprefix(b'\xef\xbb\xbf').lstrip()
        if prefix.startswith(b'#EXTM3U'):
            used_manifest = True
            local = f'http://127.0.0.1:{relay.port}/'
            url = None
            key_declared = False
            for line in prefix.decode('utf-8', 'replace').splitlines():
                line = line.strip()
                if line.startswith('#EXT-X-KEY:'):
                    key_declared = not re.search(r'(?:^|[:,])METHOD=NONE(?:,|$)', line)
                elif line.startswith(local):
                    url = line
                    break
            if not url:
                return 'manifest_only', steps
        elif key_declared and data:
            # The relay read a segment, but ciphertext is not evidence of playable media.
            return 'hls_key_declared_unverified', steps
        elif used_manifest and (offset := png_segment_ts_offset(data)) is not None:
            steps[-1]['mpegts_offset'] = offset
            steps[-1]['prefix_sha256'] = hashlib.sha256(data).hexdigest()
            return ('hls_segment_bytes' if seek else 'media_bytes'), steps
        elif mime == 'application/dash+xml' or b'<MPD' in prefix[:4096]:
            tracks = probe_dash_tracks(relay, prefix, check_cancel)
            steps.extend(tracks)
            valid = {(track['kind'], track['phase']) for track in tracks if track['verified']}
            return ('dash_track_ranges' if len(valid) == 4 else 'manifest_only'), steps
        elif (media_prefix(prefix) or prefix[4:8] in (b'moov', b'mdat', b'sidx')
              or (prefix and mime.startswith(('audio/', 'video/')) and not prefix.startswith((b'<', b'{', b'[')))):
            steps[-1]['prefix_sha256'] = hashlib.sha256(data).hexdigest()
            if seek:
                if used_manifest:
                    return 'hls_segment_bytes', steps
                if initial_total is None or initial_total <= 1:
                    return 'media_bytes_seek_unverified', steps
                offset = initial_total // 2
                check, total = probe_range(build_opener(ProxyHandler({}), NoRedirect()), url, offset,
                                           min(initial_total - offset, 512), check_cancel)
                steps.append({'phase': 'seek', 'offset': offset, **check})
                return ('media_seek_ok' if total == initial_total else 'media_bytes_seek_unverified'), steps
            return 'media_bytes', steps
        else:
            return 'non_media_response', steps
    return 'manifest_only', steps


def quark_preview_url(url):
    try:
        parts = stream_url(url)
        return (parts.scheme == 'https' and parts.port in (None, 443) and not parts.fragment
                and (parts.hostname == 'quark.cn' or parts.hostname.endswith('.quark.cn')))
    except ValueError:
        return False


def probe_original(provider, document, check_cancel, *, native_relay=None):
    """Check the DLL-supplied original only. No transfers, redirects or URL resolution."""
    steps = []
    try:
        if (provider != 'quark' or not isinstance(document, dict)
                or document.get('tvbox_resolver') not in ('mutThread', 'mutThread_mkv')):
            return {'状态': '未执行', '原因': '未取得 DLL 解析的夸克原画'}
        url, headers = player_source(document)
        local = document['tvbox_resolver'] == 'mutThread_mkv'
        if local:
            if not (native_relay and native_relay.is_native(url) and not headers and
                    re.fullmatch(r'do=__tvbox_media&id=[0-9a-f]{32}', urlsplit(url).query)):
                return {'状态': '未执行', '原因': '非当前宿主的原画代理'}
            url = native_relay.register(url, {})
        elif not quark_original_url(url):
            return {'状态': '未执行', '原因': '地址不在原画抽测范围内'}
        opener = build_opener(ProxyHandler({}), NoRedirect())
        check_cancel()
        request = Request(url, headers={**headers, 'Range': 'bytes=0-65535', 'Accept-Encoding': 'identity'})
        with opener.open(request, timeout=12) as response:
            data = response.read(65537)
            match = re.fullmatch(r'bytes 0-65535/([1-9][0-9]{0,19})', response.headers.get('Content-Range', ''), re.I)
            valid = (response.status == 206 and len(data) == 65536 and match and int(match[1]) >= 131072
                     and response.headers.get('Content-Encoding', 'identity').lower() == 'identity')
            steps.append({'phase': 'start', 'http': response.status, 'bytes': len(data), 'verified': bool(valid)})
        if not valid:
            return {'状态': '未确认', '原因': '首段范围或总长度不符合抽测要求', '请求': steps}
        total = int(match[1])
        media = media_prefix(data) and not data.removeprefix(b'\xef\xbb\xbf').startswith(b'#EXTM3U')
        check, size = probe_range(opener, url, total // 2, 65536, check_cancel, headers=headers)
        steps.append({'phase': 'middle', **check, 'verified': size == total})
        return {'状态': '通过' if media and size == total else '未确认', '媒体文件头': media,
                '原生代理': local, '请求': steps}
    except HTTPError as error:
        steps.append({'phase': 'start', 'http': error.code})
        error.close()
    except (HTTPException, OSError, ValueError):
        pass
    return {'状态': '失败', '原因': '原画请求或响应异常', '请求': steps}


def probe_preview(provider, document, check_cancel):
    """Never transfer a file or include a signed URL, MIME value or provider text in the report."""
    scope = {'quark': quark_preview_url}.get(provider)
    if scope is None:
        return {'状态': '未执行', '原因': '该网盘未配置首读范围'}
    return _probe_scoped(document, check_cancel, scope)


def public_media_url(url, *, native_segment=False):
    if not (validated := web_playback_url(url)):
        return False
    parts = urlsplit(validated)
    # File delivery hosts can be distinct from the providers' login domains.
    host = parts.hostname.rstrip('.')
    if any(host == root or host.endswith('.' + root) for root in (
            'baidupcs.com', 'aliyundrive.net', 'aliyundrive.cloud', 'alicloudccp.com', 'aliyunpds.com')):
        return False
    if (native_segment and parts.scheme == 'https' and parts.port and not parts.fragment
            and parts.path.lower().endswith(('.ts', '.m4s', '.mp4'))):
        return True
    return parts.port in (None, 443 if parts.scheme == 'https' else 80)


class PublicMediaScope:
    def __init__(self):
        self.opener = build_opener(ProxyHandler({}), PublicMediaRedirect())

    def __call__(self, target):
        return public_media_url(target)


class NativeProbeScope(PublicMediaScope):
    probe_only = True

    def __init__(self, relay, entry):
        super().__init__()
        self.relay = relay
        self.entry = entry
        self.action = relay.proxy_action(entry)
        self.blocked = False
        self.failure = None

    def __call__(self, target, *, native_segment=False):
        if (target == self.entry or public_media_url(target, native_segment=native_segment) or
                (self.action and self.relay.is_native(target) and self.relay.proxy_action(target) == self.action)):
            return True
        self.blocked = True
        return False

    def native_segment(self, target):
        return self(target, native_segment=True)


class PublicMediaRedirect(MediaRedirect):
    max_redirections = 4

    def redirect_request(self, request, fp, code, message, headers, target):
        if not public_media_url(target):
            return None
        return super().redirect_request(request, fp, code, message, headers, target)


def probe_public(document, check_cancel, *, native_relay=None):
    return _probe_scoped(document, check_cancel, public_media_url, public=True, native_relay=native_relay)


def _probe_scoped(document, check_cancel, scope, *, public=False, native_relay=None):
    check_cancel()
    owned = False
    try:
        url, headers = player_source(document)
        if public and native_relay is not None and native_relay.session is not None:
            mapped = native_relay.rewrite_native_proxy(url)
            if native_relay.is_native(mapped):
                # Only the current DLL may supply same-action child manifests.
                owned = True
                url = mapped
                scope = NativeProbeScope(native_relay, mapped)
        if not scope(url):
            return {'状态': '未执行', '原因': '地址不在首读范围内'}
        if public and {k.lower() for k in headers} - {'user-agent', 'referer', 'origin', 'x-reqtype'}:
            return {'状态': '未执行', '原因': '存在公开首读范围外的请求头'}
        with (nullcontext(native_relay) if owned else closing(PlaybackRelay())) as relay:
            if public and not owned:
                scope = PublicMediaScope()
            outcome, steps = probe_media(relay, url, headers, check_cancel, scope=scope)
            if owned and scope.failure and outcome == 'media_http_error':
                outcome = scope.failure
            elif owned and scope.blocked and outcome == 'media_http_error':
                # The relay refused a child URL before trying the upstream server.
                outcome = 'manifest_child_out_of_scope'
    except (HTTPException, OSError, ValueError):
        return {'状态': '失败', '原因': '媒体请求或响应异常'}
    fields = ('http', 'bytes', 'prefix_sha256', 'phase', 'kind', 'verified')
    status = {'media_bytes': '通过', 'manifest_only': '未确认', 'dash_track_ranges': '未确认',
              'hls_key_declared_unverified': '未确认', 'manifest_child_out_of_scope': '未确认'}
    report = {'状态': status.get(outcome, '失败'), '结果': outcome, **({'原生代理': True} if owned else {}),
              '请求': [{k: step[k] for k in fields if k in step} for step in steps]}
    return report
