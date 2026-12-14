"""Read-only 115 account/share preflight. No transfer or download requests."""

import json
import re
from collections import deque
from dataclasses import dataclass
from http.client import HTTPException
from urllib.error import HTTPError
from urllib.parse import parse_qs, urlencode, urlsplit
from urllib.request import ProxyHandler, Request, build_opener

from source_cloud_login import CloudCache, SESSION_NAMES, account_id, playback_cookie_header
from source_cloud_transfer import MEDIA, NoRedirect


ORIGIN = 'https://115.com/'
NAV = 'https://my.115.com/?ct=ajax&ac=nav'
ROOT = 'https://webapi.115.com/files'
SHARE = 'https://webapi.115.com/share/snap'
SHARE_HOSTS = frozenset(('115.com', 'www.115.com', '115cdn.com', 'www.115cdn.com'))
PAGE_LIMIT = 100
MAX_REQUESTS = 40
MAX_ENTRIES = 2000
MAX_DEPTH = 5
USER_AGENT = ('Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 '
              '(KHTML, like Gecko) Chrome/126.0.0.0 Safari/537.36')


class Pan115Error(ValueError):
    def __init__(self, stage, outcome, *, http=None, service_code=None):
        self.summary = {'stage': stage, 'outcome': outcome}
        if http is not None:
            self.summary['http'] = http
        if type(service_code) is int and 0 <= service_code <= 999999999:
            self.summary['service_code'] = service_code
        super().__init__(f'115 {stage}: {outcome}')


def pan115_share_link(value):
    if not isinstance(value, str) or len(value) > 2048 or any(ord(c) <= 32 or ord(c) == 127 for c in value):
        return None
    try:
        parts = urlsplit(value)
        share = re.fullmatch(r'/s/([a-zA-Z0-9]{1,32})/?', parts.path)
        if parts.scheme != 'https' or parts.netloc.lower() not in SHARE_HOSTS or not share:
            return None
        query = parse_qs(parts.query, keep_blank_values=True, max_num_fields=16)
        codes = query.get('password', []) + query.get('receive_code', [])
        if len(codes) > 1 or (codes and not re.fullmatch(r'[a-zA-Z0-9]{0,8}', codes[0])):
            return None
        return {'share_code': share[1], 'receive_code': codes[0] if codes else ''}
    except ValueError:
        return None


@dataclass(frozen=True)
class Pan115Video:
    file_id: str
    parts: tuple[str, ...]
    size: int | None


def numeric_field(value):
    if type(value) is int:
        return value if 0 <= value < 10**20 else None
    if isinstance(value, str) and re.fullmatch(r'(?:0|[1-9][0-9]{0,19})', value):
        return int(value)
    return None


class Pan115Preflight:
    def __init__(self, cache_dir, check_cancel):
        self.rows = CloudCache(cache_dir).load('115')
        self.check_cancel = check_cancel
        self.opener = build_opener(ProxyHandler({}), NoRedirect())

    def _get(self, stage, params=None):
        url = {'account': NAV, 'root': ROOT, 'share': SHARE}[stage]
        if params:
            url += '?' + urlencode(params)
        self.check_cancel()
        cookie = playback_cookie_header(self.rows, url)
        names = {field.split('=', 1)[0] for field in cookie.split('; ') if '=' in field}
        if not set(SESSION_NAMES['115']).issubset(names):
            raise Pan115Error(stage, 'missing_cookie')
        request = Request(url, headers={'Cookie': cookie, 'Referer': ORIGIN,
                                        'User-Agent': USER_AGENT, 'Accept': 'application/json'})
        try:
            with self.opener.open(request, timeout=8) as response:
                limit = 1024 * 1024
                payload = response.read(limit + 1)
                self.check_cancel()
                if len(payload) > limit:
                    raise Pan115Error(stage, 'response_too_large')
                try:
                    document = json.loads(payload)
                except (ValueError, RecursionError):
                    raise Pan115Error(stage, 'invalid_response') from None
        except HTTPError as error:
            error.close()
            raise Pan115Error(stage, 'http_error', http=error.code) from None
        except (OSError, HTTPException):
            raise Pan115Error(stage, 'request_failed') from None
        if not isinstance(document, dict) or type(document.get('state')) is not bool:
            raise Pan115Error(stage, 'invalid_response')
        if document['state'] is not True:
            raise Pan115Error(stage, 'rejected', service_code=document.get('errno', document.get('errNo')))
        return document

    def account(self):
        data = self._get('account').get('data')
        if not isinstance(data, dict) or not account_id(data.get('user_id')):
            raise Pan115Error('account', 'identity_missing')
        return {'stage': 'account', 'outcome': 'ok'}

    def root(self):
        data = self._get('root', {'cid': '0', 'offset': 0, 'limit': 1}).get('data')
        if not isinstance(data, list):
            raise Pan115Error('root', 'invalid_list')
        return {'stage': 'root', 'outcome': 'ok', 'has_entries': bool(data)}

    def _share_page(self, link, cid, offset):
        share, code = link.get('share_code'), link.get('receive_code')
        if (not isinstance(share, str) or not re.fullmatch(r'[a-zA-Z0-9]{1,32}', share)
                or not isinstance(code, str) or not re.fullmatch(r'[a-zA-Z0-9]{0,8}', code)):
            raise Pan115Error('share', 'invalid_link')
        data = self._get('share', {'share_code': share, 'receive_code': code, 'cid': cid,
                                   'offset': offset, 'limit': PAGE_LIMIT}).get('data')
        entries = data.get('list') if isinstance(data, dict) else None
        if (not isinstance(entries, list) or len(entries) > PAGE_LIMIT
                or any(not isinstance(row, dict) for row in entries)):
            raise Pan115Error('share', 'invalid_list')
        count = numeric_field(data.get('count'))
        if 'count' in data and count is None:
            raise Pan115Error('share', 'invalid_count')
        return entries, count

    def share(self, link):
        entries, _ = self._share_page(link, '0', 0)
        return {'stage': 'share', 'outcome': 'ok', 'entries_on_first_page': len(entries),
                'videos_on_first_page': sum(bool(row.get('fid')) and isinstance(row.get('n'), str)
                                            and row['n'].lower().endswith(MEDIA) for row in entries)}

    def share_catalog(self, link):
        """Return exact video selections in traversal order, or reject incomplete listings."""
        folders = deque([('0', ())])
        seen = {(False, '0')}
        videos = []
        calls = 0
        while folders:
            cid, path = folders.popleft()
            offset, expected = 0, None
            while True:
                self.check_cancel()
                calls += 1
                if calls > MAX_REQUESTS:
                    raise Pan115Error('share', 'catalog_limit')
                entries, count = self._share_page(link, cid, offset)
                if count is not None:
                    if expected is not None and count != expected:
                        raise Pan115Error('share', 'catalog_changed')
                    expected = count
                count_read = offset + len(entries)
                if expected is not None and (count_read > expected or (not entries and count_read < expected)):
                    raise Pan115Error('share', 'incomplete_catalog')
                for row in entries:
                    is_file = 'fid' in row
                    identifier = numeric_field(row.get('fid' if is_file else 'cid'))
                    name = row.get('n')
                    if (not identifier or not isinstance(name, str) or not 1 <= len(name) <= 512
                            or any(ord(c) < 32 or ord(c) == 127 for c in name)):
                        raise Pan115Error('share', 'invalid_entry')
                    identity = (is_file, str(identifier))
                    if identity in seen:
                        raise Pan115Error('share', 'duplicate_entry')
                    seen.add(identity)
                    if len(seen) - 1 > MAX_ENTRIES:
                        raise Pan115Error('share', 'catalog_limit')
                    parts = (*path, name)
                    if is_file:
                        if name.lower().endswith(MEDIA):
                            videos.append(Pan115Video(identity[1], parts, numeric_field(row.get('s'))))
                    else:
                        if len(parts) > MAX_DEPTH:
                            raise Pan115Error('share', 'catalog_limit')
                        folders.append((identity[1], parts))
                offset = count_read
                if (expected is not None and offset == expected) or (expected is None and len(entries) < PAGE_LIMIT):
                    break
        return videos
