"""Read-only Aliyun public share catalog. No account credentials or cloud writes."""

import json
import re
from collections import deque
from dataclasses import dataclass
from http.client import HTTPException
from urllib.error import HTTPError
from urllib.parse import parse_qs, urlsplit
from urllib.request import ProxyHandler, Request, build_opener

from source_cloud_transfer import MEDIA, NoRedirect


API = 'https://api.aliyundrive.com'
ORIGIN = 'https://www.aliyundrive.com'
HOSTS = {'alipan.com', 'www.alipan.com', 'aliyundrive.com', 'www.aliyundrive.com'}
TOKEN_PATH = '/v2/share_link/get_share_token'
LIST_PATH = '/adrive/v2/file/list_by_share'
ID = re.compile(r'[A-Za-z0-9_-]{1,128}')
PASSWORD = re.compile(r'[A-Za-z0-9]{0,16}')
PAGE_LIMIT = 100
MAX_PAGES = 40
MAX_ENTRIES = 2000
MAX_DEPTH = 5


class AliyunCatalogError(ValueError):
    def __init__(self, stage, outcome, *, http=None):
        self.summary = {'stage': stage, 'outcome': outcome}
        if http is not None:
            self.summary['http'] = http
        super().__init__(f'Aliyun {stage}: {outcome}')


def aliyun_share_link(value):
    if not isinstance(value, str) or len(value) > 2048 or any(ord(c) <= 32 or ord(c) == 127 for c in value):
        return None
    try:
        parts = urlsplit(value)
        match = re.fullmatch(r'/s/([A-Za-z0-9_-]{1,128})(?:/folder/([A-Za-z0-9_-]{1,128}))?/?', parts.path)
        if parts.scheme != 'https' or parts.netloc.lower() not in HOSTS or not match:
            return None
        query = parse_qs(parts.query, keep_blank_values=True, max_num_fields=16)
        codes = query.get('pwd', []) + query.get('password', [])
        if len(codes) > 1 or (codes and not PASSWORD.fullmatch(codes[0])):
            return None
        return match[1], match[2] or 'root', codes[0] if codes else ''
    except ValueError:
        return None


@dataclass(frozen=True)
class AliyunVideo:
    file_id: str
    parts: tuple[str, ...]
    size: int | None
    parent_id: str = 'root'


class AliyunShareCatalog:
    def __init__(self, check_cancel):
        self.check_cancel = check_cancel
        self.opener = build_opener(ProxyHandler({}), NoRedirect())

    def _post(self, path, payload, token=None):
        if path not in (TOKEN_PATH, LIST_PATH):
            raise ValueError('unsupported Aliyun catalog endpoint')
        stage = 'share_token' if path == TOKEN_PATH else 'share_catalog'
        self.check_cancel()
        headers = {'Origin': ORIGIN, 'Referer': ORIGIN + '/', 'Accept': 'application/json',
                   'Content-Type': 'application/json', 'x-canary': 'client=web,app=share,version=v2.3.1'}
        if token is not None:
            headers['x-share-token'] = token
        request = Request(API + path, data=json.dumps(payload).encode(), headers=headers)
        try:
            with self.opener.open(request, timeout=8) as response:
                limit = 1024 * 1024
                data = response.read(limit + 1)
        except HTTPError as error:
            error.close()
            raise AliyunCatalogError(stage, 'http_error', http=error.code) from None
        except (OSError, HTTPException):
            raise AliyunCatalogError(stage, 'request_failed') from None
        self.check_cancel()
        if len(data) > limit:
            raise AliyunCatalogError(stage, 'response_too_large')
        try:
            doc = json.loads(data)
        except (ValueError, RecursionError):
            raise AliyunCatalogError(stage, 'invalid_response') from None
        if not isinstance(doc, dict) or doc.get('code'):
            raise AliyunCatalogError(stage, 'rejected')
        return doc

    def catalog(self, link):
        parsed = aliyun_share_link(link)
        if not parsed:
            raise AliyunCatalogError('share_token', 'invalid_link')
        share_id, root, password = parsed
        token = self._post(TOKEN_PATH, dict(share_id=share_id, share_pwd=password)).get('share_token')
        if not isinstance(token, str) or not re.fullmatch(r'[!-~]{1,4096}', token):
            raise AliyunCatalogError('share_token', 'token_missing')
        pending, seen, videos = deque([(root, ())]), {root}, []
        pages = 0
        while pending:
            parent, parts = pending.popleft()
            marker, previous = '', set()
            while True:
                pages += 1
                if pages > MAX_PAGES:
                    raise AliyunCatalogError('share_catalog', 'catalog_limit')
                payload = dict(share_id=share_id, parent_file_id=parent, limit=PAGE_LIMIT,
                               order_by='created_at', order_direction='DESC')
                if marker:
                    payload['marker'] = marker
                doc = self._post(LIST_PATH, payload, token)
                entries, marker = doc.get('items'), doc.get('next_marker')
                if (not isinstance(entries, list) or len(entries) > PAGE_LIMIT or not isinstance(marker, str)
                        or len(marker) > 4096 or (marker and (not entries or marker in previous))):
                    raise AliyunCatalogError('share_catalog', 'invalid_page')
                for row in entries:
                    if not isinstance(row, dict):
                        raise AliyunCatalogError('share_catalog', 'invalid_entry')
                    file_id, name, kind = row.get('file_id'), row.get('name'), row.get('type')
                    if (not isinstance(file_id, str) or not ID.fullmatch(file_id) or kind not in ('file', 'folder')
                            or not isinstance(name, str) or not 1 <= len(name) <= 512
                            or any(ord(c) < 32 or ord(c) == 127 for c in name)):
                        raise AliyunCatalogError('share_catalog', 'invalid_entry')
                    if file_id in seen:
                        raise AliyunCatalogError('share_catalog', 'duplicate_entry')
                    seen.add(file_id)
                    path = (*parts, name)
                    if len(seen) - 1 > MAX_ENTRIES or (kind == 'folder' and len(path) > MAX_DEPTH):
                        raise AliyunCatalogError('share_catalog', 'catalog_limit')
                    if kind == 'folder':
                        pending.append((file_id, path))
                    elif name.lower().endswith(MEDIA):
                        size = row.get('size')
                        videos.append(AliyunVideo(file_id, path, size if type(size) is int and size >= 0 else None, parent))
                if not marker:
                    break
                previous.add(marker)
        return videos


def aliyun_cdn_url(url):
    if (not isinstance(url, str) or not 1 <= len(url) <= 8192
            or any(ord(c) <= 32 or ord(c) == 127 for c in url)):
        return False
    try:
        parts = urlsplit(url)
        return (parts.scheme == 'https' and parts.port in (None, 443)
                and parts.username is None and not parts.fragment
                and bool(re.fullmatch(r'(?:[a-z0-9-]+\.)+aliyundrive\.net', parts.hostname or '')))
    except ValueError:
        return False


def aliyun_preview_urls(document, link, file_id):
    """Accept only completed HLS renditions for the exact expected share/file."""
    parsed = aliyun_share_link(link)
    if (not parsed or not isinstance(file_id, str) or not ID.fullmatch(file_id)
            or not isinstance(document, dict) or document.get('share_id') != parsed[0]
            or document.get('file_id') != file_id):
        raise AliyunCatalogError('preview', 'selection_mismatch')
    info = document.get('video_preview_play_info')
    rows = info.get('live_transcoding_task_list') if isinstance(info, dict) else None
    if not isinstance(rows, list) or len(rows) > 32:
        raise AliyunCatalogError('preview', 'invalid_response')
    matches = {}
    for row in rows:
        if not isinstance(row, dict) or row.get('status') != 'finished':
            continue
        url, height = row.get('preview_url'), row.get('template_height')
        if not aliyun_cdn_url(url) or not urlsplit(url).path.endswith('.m3u8'):
            continue
        height = height if type(height) is int and 0 < height <= 16384 else 0
        matches[url] = max(height, matches.get(url, 0))
    if not matches:
        raise AliyunCatalogError('preview', 'no_hls_rendition')
    return tuple(sorted(matches, key=matches.__getitem__, reverse=True))
