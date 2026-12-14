"""Subscription discovery for the TVBoxCore channel analyzer."""

import base64
import binascii
import hashlib
import html
import json
import os
import re
import stat
import subprocess
import sys
import tempfile
import zipfile
import time
from collections import OrderedDict
from contextlib import contextmanager
from threading import Lock
from xml.etree import ElementTree
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from email.message import Message
from http.client import HTTPException
from io import BytesIO
from pathlib import Path
from urllib.error import HTTPError
from urllib.parse import unquote, urljoin, urlsplit
from source_http_input import CachedCarrier, HttpInput, _http_input, bounded_read, http_worker, remote, resolve

from source_json import encode_json
from replay_misatv_channel import subscription
from inspect_jar_protection import carrier_format, inspect_carrier
from source_analyzer_settings import DEFAULT_CACHE_DIR, worker_count
from source_cancellation import cancellation_scope, current_check, run_command


TEXT_LIMIT = 8 * 1024 * 1024
CARRIER_LIMIT = 100 * 1024 * 1024
SCRIPT_TYPES = {'.py': 'Python', '.js': 'JS', '.mjs': 'JS', '.php': 'PHP'}
STRONG_ETAG = re.compile(r'"[^"\x00-\x20\x7f]*"')


_PIN_LOCKS = tuple(Lock() for _ in range(32))
_INSPECTION_LOCKS = tuple(Lock() for _ in range(32))
_INSPECTIONS = OrderedDict()
_INSPECTION_CACHE_LOCK = Lock()


@contextmanager
def cancellable_lock(lock):
    check = current_check()
    while not lock.acquire(timeout=.1):
        if check is not None:
            check()
    try:
        if check is not None:
            check()
        yield
    finally:
        lock.release()


def cached_inspection(data, enabled, *, verified_sha256=None):
    if not enabled:
        return inspect_carrier(data)
    key = verified_sha256 or fingerprint(data)
    with cancellable_lock(_INSPECTION_LOCKS[hash(key) % len(_INSPECTION_LOCKS)]):
        with _INSPECTION_CACHE_LOCK:
            existing = _INSPECTIONS.get(key)
            if existing is not None:
                _INSPECTIONS.move_to_end(key)
        if existing is not None:
            return json.loads(existing)
        result = inspect_carrier(data, verified_sha256=key)
        payload = json.dumps(result, ensure_ascii=False, separators=(',', ':')).encode()
        if len(payload) <= 512 * 1024:
            with _INSPECTION_CACHE_LOCK:
                _INSPECTIONS[key] = payload
                while len(_INSPECTIONS) > 16:
                    _INSPECTIONS.popitem(last=False)
        return result


def read_local_file(path, limit):
    with Path(path).open('rb') as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode):
            return bounded_read(stream, limit)
        if info.st_size > limit:
            raise ValueError(f'载体超过大小上限 {limit} 字节')
        # Request the observed size plus one byte to detect a concurrent append.
        data = stream.read(info.st_size + 1)
        if len(data) <= info.st_size:
            return data
        if len(data) > limit:
            raise ValueError(f'载体超过大小上限 {limit} 字节')
        return data + bounded_read(stream, limit - len(data))


def http_input(location, timeout, limit, headers=None):
    if current_check() is not None:
        # urllib can block in DNS, TLS or a body read. A disposable process also
        # releases those sockets on Stop, without shortening normal timeouts.
        python = Path(sys.executable)
        if python.name.lower() == 'pythonw.exe':
            python = python.with_name('python.exe')
        result = run_command([python, '-S', '-B', Path(__file__).with_name('source_http_input.py').resolve()],
                             input=json.dumps([location, timeout, limit, headers]).encode(), capture_output=True,
                             creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
        if result.returncode or b'\n' not in result.stdout:
            raise OSError('HTTP 下载进程异常退出')
        line, data = result.stdout.split(b'\n', 1)
        kind, *info = json.loads(line)
        if kind == 'io':
            raise OSError(info[0])
        if kind == 'invalid':
            raise ValueError(info[0])
        final, status, pairs = info[:3]
        parsed_headers = Message()
        for name, value in pairs:
            parsed_headers[name] = value
        if kind == 'http_error':
            raise HTTPError(final, status, info[3], parsed_headers, None)
        return HttpInput(final, data, status, parsed_headers)
    return _http_input(location, timeout, limit, headers)


def read_input(location, timeout, limit, *, headers=None):
    if remote(location):
        response = http_input(location, timeout, limit, headers)
        return response.final, response.data, response.status
    return location, read_local_file(location, limit), None


def carrier_index(cache_dir, location):
    return cache_dir / 'http' / (fingerprint(location.encode()) + '.json')


def checked_carrier(path, expected_md5=''):
    try:
        data = read_local_file(path, CARRIER_LIMIT)
    except (OSError, ValueError):
        return None
    if fingerprint(data) != path.parent.name:
        return None
    if expected_md5 and hashlib.md5(data, usedforsecurity=False).hexdigest() != expected_md5:
        return None
    return data


def read_http_carrier(location, timeout, expected_md5, cache_dir, *, allow_exact_pin=False):
    headers = {'Cache-Control': 'no-cache'}
    if cache_dir is None:
        return http_input(location, timeout, CARRIER_LIMIT, headers)
    try:
        record = json.loads(carrier_index(cache_dir, location).read_text(encoding='utf-8'))
        digest, name = record['sha256'], record['name']
        final, etag, modified = record['final'], record['etag'], record['last_modified']
        if not all(isinstance(value, str) for value in (digest, name, final, etag, modified)):
            raise ValueError('载体缓存索引字段无效')
        if not re.fullmatch(r'[0-9a-f]{64}', digest) or name not in (digest + '.jar', digest + '.dex'):
            raise ValueError('载体缓存索引路径无效')
    except (OSError, ValueError, TypeError, KeyError, RecursionError):
        return http_input(location, timeout, CARRIER_LIMIT, headers)
    path = cache_dir / digest / name
    if allow_exact_pin and expected_md5:
        if record.get('exact_pin_reuse') is True:
            if (data := checked_carrier(path, expected_md5)) is not None:
                cached = CachedCarrier(path, final, None, '命中精确 MD5 缓存（无网络请求）')
                return HttpInput(final, data, None, Message(), cached)
            # A known-bad or differently pinned local body cannot satisfy a 304.
            return http_input(location, timeout, CARRIER_LIMIT, headers)
        if 'exact_pin_reuse' not in record:
            # Refresh legacy records once so their original HTTP cache policy is known.
            return http_input(location, timeout, CARRIER_LIMIT, headers)
    if path.is_file():
        if STRONG_ETAG.fullmatch(etag):
            headers['If-None-Match'] = etag
        elif modified and '\r' not in modified and '\n' not in modified:
            headers['If-Modified-Since'] = modified
    try:
        return http_input(location, timeout, CARRIER_LIMIT, headers)
    except HTTPError as error:
        if error.code != 304 or len(headers) == 1:
            raise
        with error:
            tag = error.headers.get('ETag')
            if error.geturl() == final and (not tag or not etag or tag == etag):
                data = checked_carrier(path, expected_md5)
                if data is not None:
                    cached = CachedCarrier(path, final, 304, '命中缓存（HTTP 304）')
                    return HttpInput(final, data, 304, error.headers, cached)
    # A 304 only applies to the stored URL and a locally intact body.
    return http_input(location, timeout, CARRIER_LIMIT, {'Cache-Control': 'no-cache'})


def atomic_cache_write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(data)
        temporary.replace(path)
    finally:
        if temporary is not None:
            try:
                temporary.unlink(missing_ok=True)
            except OSError:
                pass


def store_http_carrier(location, response, digest, cache_dir):
    if response.cached is not None:
        return response.cached
    name = digest + ('.dex' if response.data.startswith(b'dex\n') else '.jar')
    path = cache_dir / digest / name
    if checked_carrier(path) is None:
        try:
            atomic_cache_write(path, response.data)
        except OSError:
            # The verified response can still be staged in this task's directory.
            return None
        decision = '已下载并缓存'
    else:
        decision = '下载校验一致，复用缓存'
    cache_control = {directive.strip().lower() for directive in
                     response.headers.get('Cache-Control', '').split(',')}
    validate = response.status == 200 and 'no-store' not in cache_control and response.headers.get('Vary') != '*'
    revalidate = any(rule.split('=', 1)[0].strip() in {'no-cache', 'must-revalidate', 'proxy-revalidate'}
                     for rule in cache_control)
    record = {'sha256': digest, 'name': name, 'final': response.final,
              'etag': response.headers.get('ETag', '') if validate else '',
              'last_modified': response.headers.get('Last-Modified', '') if validate else '',
              'exact_pin_reuse': validate and not revalidate}
    try:
        atomic_cache_write(carrier_index(cache_dir, location), json.dumps(record).encode())
    except OSError:
        decision = '载体可用，缓存索引未更新'
    return CachedCarrier(path, response.final, response.status, decision)


def parse_config(data, *, allow_cbc=True):
    def parse(payload):
        try:
            text = payload.decode('utf-8-sig').strip()
            result = subscription(text, strict=False)
            if isinstance(result, dict):
                return result
        except (ValueError, RecursionError):
            pass
        return None

    if pre := re.search(rb'<pre(?:\s[^>]*)?>(.*?)</pre\s*>', data, re.IGNORECASE | re.DOTALL):
        data = html.unescape(pre[1].decode('utf-8', errors='replace')).encode()
    data = data.strip()
    if allow_cbc and data.startswith(b'2423') and re.fullmatch(rb'[\da-fA-F\s]+', data):
        script = Path(__file__).with_name('decode_config_cbc.py')
        python = script.resolve().parents[1] / 'analyzer-runtime/xiugou/dist/pyruntime/python.exe'
        if not python.is_file():
            raise ValueError('2423 配置需要工具目录内的 Python 运行时')
        try:
            decoded = run_command([python, script], input=data, capture_output=True, timeout=10,
                                     creationflags=subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0)
        except subprocess.TimeoutExpired as error:
            raise ValueError('解码 2423 配置超时') from error
        if decoded.returncode:
            raise ValueError('2423 配置正文无效')
        return parse_config(decoded.stdout, allow_cbc=False)

    document = parse(data)
    if document is not None:
        return document
    marker = re.search(rb'[A-Za-z0-9]{8}\*\*', data)
    whole = re.sub(rb'\s+', b'', data[marker.end():] if marker else data)
    tokens = [whole] if re.fullmatch(rb'[A-Za-z0-9+/=_-]+', whole) else []
    tokens.extend(match[0] for match in reversed(list(re.finditer(rb'[A-Za-z0-9+/=]{32,}', data))))
    for token in tokens:
        try:
            decoded = base64.b64decode(token + b'=' * (-len(token) % 4), altchars=b'-_', validate=True)
        except binascii.Error:
            continue
        result = parse(decoded)
        if result is not None and ('sites' in result or 'urls' in result):
            return result
    raise ValueError('响应正文无法解析为订阅 JSON 或 Base64 配置')


@dataclass
class Channel:
    branch: tuple
    base: str
    site: dict
    default_jar: str
    branch_id: tuple = ()
    direct_kind: str = ''
    direct_input: str = ''
    direct_cache: CachedCarrier | None = None
    vip_flags: tuple[str, ...] = ()

    @property
    def key(self):
        return str(self.site.get('key') or self.site.get('name') or '')

    @property
    def name(self):
        return str(self.site.get('name') or self.key)

    @property
    def api(self):
        return str(self.site.get('api') or '').strip()

    @property
    def kind(self):
        if self.direct_kind:
            return self.direct_kind
        site_type = str(self.site.get('type'))
        if site_type == '4':
            return 'HTTP'
        api = self.api.split('?', 1)[0].split('#', 1)[0].lower()
        if api == 'catnode':
            return 'CatNode'
        if api.startswith('py_') or api.endswith('.py'):
            return 'Python'
        if api.endswith('.php') and site_type == '3':
            return 'PHP'
        if api.startswith(('js:', './js/')) or api.endswith('.js'):
            return 'JS'
        ext = self.site.get('ext')
        script_ext = ext if isinstance(ext, str) else ''
        if script_ext.lstrip().startswith('{'):
            try:
                ext = json.loads(script_ext)
            except ValueError:
                pass
        if (api in ('csp_gm', 'gm') or (isinstance(ext, dict) and 'js' in ext) or
                script_ext.split('?', 1)[0].lower().endswith('.js')):
            return 'JS'
        if api.startswith('csp_') or site_type == '3':
            return 'JAR/DEX'
        if site_type in ('0', '1'):
            return 'CMS'
        return {'2': 'Android', '5': 'Kazumi'}.get(site_type, '未知')


@dataclass
class SubscriptionNode:
    path: tuple
    branch: tuple
    transport: str
    host: str = ''
    http_status: int | None = None
    size: int | None = None
    redirected: bool = False
    channel_count: int = 0
    live_count: int = 0
    error: str = ''


def source_filename(location):
    return Path(unquote(urlsplit(location).path) if remote(location) else location).name


def split_carrier(value):
    source, *checksums = re.split(r';\s*md5\s*;', value.strip(), maxsplit=1, flags=re.IGNORECASE)
    expected = checksums[0].split(';', 1)[0].strip().lower() if checksums else ''
    return source.strip(), expected


def direct_source(location, final, data):
    suffixes = [Path(source_filename(value)).suffix.lower() for value in (final, location)]
    if data.startswith(b'dex\n') or any(suffix in ('.jar', '.dex') for suffix in suffixes):
        return 'JAR/DEX', 3, None
    if data.startswith(b'PK') and zipfile.is_zipfile(BytesIO(data)):
        with zipfile.ZipFile(BytesIO(data)) as archive:
            if any(name.endswith('.class') or re.fullmatch(r'classes\d*\.dex', name)
                   for name in archive.namelist()):
                return 'JAR/DEX', 3, None
    if len(data) > TEXT_LIMIT:
        raise ValueError(f'文本入口超过大小上限 {TEXT_LIMIT} 字节')
    text = data.removeprefix(b'\xef\xbb\xbf').lstrip()
    if re.match(rb'(?:<\?xml[^>]*>\s*)?<rss(?:\s|>)', text, re.I):
        return 'CMS', 0, None
    try:
        document = parse_config(data)
    except ValueError:
        if not text or re.match(rb'<!doctype\s+html\b|<(?:html|head|body)\b', text, re.I):
            raise
        for suffix in suffixes:
            if suffix in SCRIPT_TYPES:
                return SCRIPT_TYPES[suffix], 3, None
        if re.search(rb'^\s*class\s+Spider\s*[:(]', text, re.M):
            return 'Python', 3, None
        if re.search(rb'^\s*(?:export\s|module\.exports\b|(?:var|let|const)\s+rule\s*=|(?:async\s+)?function\s+home\s*\()', text, re.M):
            return 'JS', 3, None
        raise
    if not {'sites', 'urls', 'lives', 'live', 'flutter.kniephos.profiles'} & document.keys():
        if any(isinstance(document.get(key), list) for key in ('class', 'list')):
            return 'CMS', 1, None
        if any(suffix in ('.js', '.mjs') for suffix in suffixes) or 'js' in document:
            return 'JS', 3, None
    return '', 0, document


def discover(root, timeout, max_depth, max_nodes, *, check_cancel=None, on_visit=None,
             cat_import=None, retain_direct_cache=False, cache_dir=DEFAULT_CACHE_DIR, workers=1):
    workers = worker_count(workers)
    pool = ThreadPoolExecutor(max_workers=workers) if workers > 1 else None
    try:
        return _discover(root, timeout, max_depth, max_nodes, check_cancel, on_visit,
                         cat_import, retain_direct_cache, cache_dir, pool, workers)
    finally:
        if pool is not None:
            pool.shutdown(cancel_futures=True)


def _discover(root, timeout, max_depth, max_nodes, check_cancel, on_visit,
              cat_import, retain_direct_cache, cache_dir, pool, workers):
    channels, issues, nodes = [], [], []
    fetched = {}
    prefetch = {}

    def make_node(location, path, branch):
        online = remote(location)
        host = (urlsplit(location).hostname or '') if online else ''
        node = SubscriptionNode(path, branch, 'HTTP' if online else '文件', host)
        nodes.append(node)
        if check_cancel is not None:
            check_cancel()
        if on_visit is not None:
            on_visit(branch)
        return node

    def issue(node, error):
        node.error = str(error)
        issues.append((node.branch, node.error))

    def read_online(location):
        with cancellation_scope(check_cancel or current_check()):
            return fetch_online(location)

    def fetch_online(location):
        if check_cancel is not None:
            check_cancel()
        requested, expected = split_carrier(location)
        try:
            response = read_http_carrier(requested, timeout, expected, cache_dir)
            endpoint = urlsplit(requested)
            if (endpoint.hostname == 'www.iyouhun.com' and endpoint.path == '/tv/xhb'
                    and b'URL using bad/illegal format or missing URL' in response.data):
                response = read_http_carrier('http://hb.xn--yet24tmq1a.site:25252/仅供测试',
                                             min(timeout, 8), expected, cache_dir)
            return response
        except HTTPError as error:
            error.close()
            raise

    def fetch(location, node):
        try:
            requested, expected = split_carrier(location)
            if location not in fetched:
                response = None
                cached = None
                if remote(requested):
                    future = prefetch.pop(location, None)
                    response = future.result() if future is not None else read_online(location)
                    final, data, status = response.final, response.data, response.status
                else:
                    final, data, status = read_input(requested, timeout, CARRIER_LIMIT)
                if check_cancel is not None:
                    check_cancel()
                node.size, node.http_status = len(data), status
                node.redirected = final != requested
                if remote(final):
                    node.host = urlsplit(final).hostname or node.host
                if remote(requested) and urlsplit(requested).path.lower().endswith('.js.md5') and cat_import:
                    checksum = data.strip().lower()
                    if not re.fullmatch(rb'[0-9a-f]{32}', checksum):
                        raise ValueError('CatNode MD5 清单无效')
                    document = cat_import(requested, checksum.decode(), timeout)
                    kind, site_type = '', 0
                else:
                    kind, site_type, document = direct_source(requested, final, data)
                    if cache_dir is not None and response is not None and kind == 'JAR/DEX':
                        cached = store_http_carrier(requested, response, fingerprint(data), cache_dir)
                fetched[location] = final, len(data), status, kind, site_type, document, cached
            final, node.size, node.http_status, kind, site_type, document, cached = fetched[location]
            node.redirected = final != requested
            if remote(final):
                node.host = urlsplit(final).hostname or node.host
            if kind:
                name = ('XML 接口' if site_type == 0 else 'JSON 接口') if kind == 'CMS' and remote(final) else (
                    source_filename(final) or source_filename(requested) or kind)
                site = {'key': 'direct', 'name': name, 'type': site_type, 'api': final}
                channels.append(Channel(node.branch, final, site, '', node.path, kind, location,
                                        cached if retain_direct_cache else None))
                node.channel_count = 1
            return final, document
        except HTTPError as error:
            node.http_status = error.code
            error.close()
            issue(node, error)
        except (OSError, ValueError, RuntimeError, HTTPException, zipfile.BadZipFile) as error:
            issue(node, error)
        return location, None

    def child_link(base, item):
        value = (item.get('url') or item.get('api')) if isinstance(item, dict) else item
        if not isinstance(value, str) or not value.strip():
            raise ValueError('子订阅缺少 URL')
        return resolve(base, value.strip())

    def read_siblings(base, links, index, ancestors):
        # Reserve one slot for the current branch; only the traversal thread commits results.
        limit = min(workers - 1, max_nodes - len(nodes) - 1)
        if limit <= 0:
            return
        for item in links[index:index + limit]:
            if len(prefetch) >= limit:
                break
            if check_cancel is not None:
                check_cancel()
            try:
                location = child_link(base, item)
            except ValueError:
                continue
            if remote(location) and location not in ancestors and location not in fetched and location not in prefetch:
                prefetch[location] = pool.submit(read_online, location)

    def visit(location, node, ancestors, document=None):
        if len(node.path) - 1 > max_depth:
            issue(node, '达到子订阅深度上限')
            return
        if location in ancestors:
            issue(node, '子订阅循环引用')
            return
        base = location
        if document is None:
            base, document = fetch(location, node)
            if document is None:
                return
            if base in ancestors:
                issue(node, '子订阅重定向循环引用')
                return

        jar = document.get('spider')
        default_jar = jar if isinstance(jar, str) else ''
        configured_flags = document.get('flags')
        vip_flags = ()
        if isinstance(configured_flags, list):
            vip_flags = tuple(flag.strip() if isinstance(flag, str) else encode_json(flag)
                              for flag in configured_flags if flag is not None)
        sites = document.get('sites')
        if isinstance(sites, list):
            for site in sites:
                if isinstance(site, dict) and site.get('api'):
                    site = {'type': 0, **site}
                    channels.append(Channel(node.branch, base, site, default_jar, node.path, vip_flags=vip_flags))
                    node.channel_count += 1
        lives = document.get('lives', document.get('live'))
        if isinstance(lives, list):
            node.live_count = len(lives)
        links = document.get('urls')
        if not isinstance(links, list):
            if not node.channel_count and not node.live_count:
                error = document.get('error')
                issue(node, error if isinstance(error, str) and error else '订阅未提供可读站点、直播或子仓')
            return

        ancestors = ancestors | {location, base}
        for index, item in enumerate(links, 1):
            name = item.get('name') if isinstance(item, dict) else ''
            path, branch = (*node.path, index), (*node.branch, str(name or index))
            if len(nodes) >= max_nodes:
                issue(node, '达到子订阅数量上限')
                break
            try:
                child = child_link(base, item)
            except ValueError as error:
                issue(make_node('', path, branch), error)
                continue
            if pool is not None and len(node.path) <= max_depth:
                read_siblings(base, links, index, ancestors)
            visit(child, make_node(child, path, branch), ancestors)

    source = make_node(root, (1,), ('源地址' if remote(root) else '入口',))
    base, document = fetch(root, source)
    if document is None:
        return channels, issues, nodes
    profiles = document.get('flutter.kniephos.profiles')
    if profiles is None:
        visit(base, source, set(), document)
    else:
        if isinstance(profiles, str):
            profiles = json.loads(profiles)
        if not isinstance(profiles, list):
            raise ValueError('MisaTV profiles 字段应为数组')
        active = document.get('flutter.kniephos.activeProfile')
        profiles = sorted((p for p in profiles if isinstance(p, dict)),
                          key=lambda p: p.get('id') != active)
        for index, profile in enumerate(profiles, 2):
            if len(nodes) > max_nodes:
                break
            branch = (str(profile.get('name') or profile.get('id') or 'MisaTV'),)
            node = make_node('', (index,), branch)
            node.transport = 'MisaTV 缓存'
            if len(nodes) > max_nodes:
                issue(node, '达到子订阅数量上限')
                break
            try:
                config = parse_config(str(profile.get('rawJson') or '').encode())
                origin = profile.get('baseUrl') or profile.get('url')
                visit(resolve(base, origin) if origin else base, node, set(), config)
            except ValueError as error:
                issue(node, error)
    return channels, issues, nodes


def fingerprint(data):
    return hashlib.sha256(data).hexdigest()


def cms_snapshot(data, site_type):
    if site_type == 1:
        return parse_config(data)
    try:
        root = ElementTree.fromstring(data)
    except ElementTree.ParseError as error:
        raise ValueError(f'CMS XML 格式无效。{error}') from error
    if root.tag != 'rss':
        raise ValueError('CMS XML 缺少 rss 根节点')
    return {
        'class': [{'type_id': node.get('id', ''), 'type_name': node.text or ''}
                  for node in root.findall('class/ty')],
        'list': [{'vod_id': node.findtext('id', ''), 'vod_name': node.findtext('name', ''),
                  'vod_play_from': '$$$'.join(line.get('flag', '') for line in node.findall('dl/dd')),
                  'vod_play_url': '$$$'.join(line.text or '' for line in node.findall('dl/dd'))}
                 for node in root.findall('list/video')],
    }


def read_pinned_carrier(location, timeout, expected, cache_dir):
    # One writer per cache/URL per process. Waiting workers remain cancellable.
    lock_key = hash((cache_dir, location)) % len(_PIN_LOCKS)
    with cancellable_lock(_PIN_LOCKS[lock_key]):
        response = read_http_carrier(location, timeout, expected, cache_dir, allow_exact_pin=True)
        if response.cached is None and hashlib.md5(response.data, usedforsecurity=False).hexdigest() == expected:
            cached = store_http_carrier(location, response, fingerprint(response.data), cache_dir)
            response = HttpInput(response.final, response.data, response.status, response.headers, cached)
        return response


def prepare_jar(channel, override, folder, timeout, metadata, cache_dir):
    if channel.direct_kind == 'JAR/DEX':
        carrier = channel.direct_input
    elif channel.api.startswith('csp_'):
        carrier = channel.site.get('jar') or channel.site.get('spider') or channel.default_jar
    else:
        carrier = channel.api
    if not (carrier or override):
        raise ValueError('频道和订阅均未指定 JAR，可用 --jar 指定缓存文件')
    source, expected = split_carrier(str(carrier or ''))
    expected = expected if re.fullmatch(r'[a-f0-9]{32}', expected) else ''
    location = resolve('', override) if override else resolve(channel.base, source)
    metadata['来源'] = '手动指定' if override else '直接输入' if channel.direct_kind else '订阅声明'
    metadata['下载链接' if remote(location) else '原始文件路径'] = location
    if override and source:
        try:
            metadata['声明载体地址'] = resolve(channel.base, source)
        except ValueError:
            metadata['声明载体地址'] = source
    response = None
    cached = None
    started = time.perf_counter()
    try:
        if remote(location):
            previous = channel.direct_cache if not override else None
            data = (checked_carrier(previous.path, expected)
                    if cache_dir is not None and previous and previous.path.parent.parent == cache_dir else None)
            if data is None:
                pinned = bool(expected and not override and cache_dir is not None)
                response = (read_pinned_carrier(location, timeout, expected, cache_dir) if pinned
                            else read_http_carrier(location, timeout, expected, cache_dir))
                final, data, status = response.final, response.data, response.status
            else:
                cached = previous
                final, status = cached.final, cached.status
        else:
            final, data, status = read_input(location, timeout, CARRIER_LIMIT)
    except HTTPError as error:
        with error:
            metadata['HTTP 状态'] = error.code
            metadata['最终下载链接'] = error.geturl()
        raise
    except HTTPException as error:
        raise ValueError(f'读取 JAR 响应失败。{error}') from error
    io_ms = round((time.perf_counter() - started) * 1000, 1)
    started = time.perf_counter()
    # These paths only return a cached carrier after verifying this exact body
    # against its content-addressed directory and the supplied pin (if any).
    verified = response.cached if response is not None else cached
    pin_matches = bool(verified) if expected else None
    if expected and not verified:
        pin_matches = hashlib.md5(data, usedforsecurity=False).hexdigest() == expected
    protection = cached_inspection(data, cache_dir is not None,
                                   verified_sha256=verified.path.parent.name if verified else None)
    metadata.update(SHA256=protection['sha256'], 字节数=len(data), 读取毫秒=io_ms,
                    检查毫秒=round((time.perf_counter() - started) * 1000, 1))
    if status is not None:
        metadata['HTTP 状态'] = status
        metadata['最终下载链接'] = final
    kind, entries = carrier_format(protection)
    metadata['格式'] = kind
    if remote(location) and kind == '未知载体' and len(data) <= TEXT_LIMIT:
        try:
            reply = json.loads(data)
        except (ValueError, RecursionError):
            reply = None
        if isinstance(reply, dict) and 'error' in reply:
            # Never include the upstream error body in analyzer diagnostics or JAR caches.
            raise ValueError('JAR 下载地址返回 JSON 错误响应，未取得 JAR / DEX 载体')
    if cache_dir is not None and response is not None:
        if not expected or pin_matches:
            cached = store_http_carrier(location, response, protection['sha256'], cache_dir)
    if cached is not None:
        metadata['本地缓存路径'] = str(cached.path)
        metadata['缓存状态'] = cached.decision
    elif cache_dir is not None and response is not None and (not expected or pin_matches):
        metadata['缓存状态'] = '缓存写入失败，使用本次下载'
    if expected:
        metadata['声明 MD5 一致'] = pin_matches
    suffix = '.dex' if kind == 'DEX' else '.jar'
    if kind != '未知载体':
        metadata['DEX'] = entries
    if protection['container'] == 'zip':
        metadata['.class 数量'] = protection['class_entries']
    path = folder / ('spider' + suffix)
    path.write_bytes(data)
    inspections = {'原始载体': protection}
    if kind == 'DEX JAR' and not remote(location):
        companion_name = metadata['SHA256'] + '.jar'
        companion = Path(location).parent / 'payload-dex' / companion_name
        if companion.exists():
            metadata['旁载 DEX 原始文件路径'] = str(companion)
            try:
                _, payload, _ = read_input(str(companion), timeout, 256 * 1024 * 1024)
                destination = folder / 'payload-dex'
                destination.mkdir(exist_ok=True)
                (destination / companion_name).write_bytes(payload)
            except (OSError, ValueError):
                metadata['旁载 DEX 读取状态'] = '复制失败'
            else:
                companion_protection = cached_inspection(payload, cache_dir is not None)
                inspections['旁载 DEX JAR'] = companion_protection
                metadata['旁载 DEX SHA256'] = companion_protection['sha256']
                metadata['旁载 DEX 字节数'] = len(payload)
    return path, inspections


def inspect_script(channel, timeout):
    api = channel.api
    if api.startswith(('assets://', 'clan://localhost/')):
        return {'来源': 'MisaTV 应用资源', '读取状态': '需要宿主资产包'}
    if api.startswith(('js:', 'py_')):
        return {'来源': '脚本运行时标识', '读取状态': '需要宿主解析标识'}
    metadata = script_carrier(resolve(channel.base, api), timeout)
    ext = ext_argument(channel.site.get('ext'), channel.base)
    suffix = '.js' if channel.kind == 'JS' else '.py'
    if isinstance(ext, str) and remote(ext) and urlsplit(ext).path.lower().endswith(suffix):
        try:
            metadata['ext 规则'] = script_carrier(resolve('', ext), timeout)
        except (OSError, ValueError, HTTPException):
            metadata['ext 规则'] = {'读取状态': '读取失败'}
    return metadata


def script_carrier(location, timeout):
    try:
        _, data, status = read_input(location, timeout, 8 * 1024 * 1024)
    except HTTPError as error:
        status = error.code
        error.close()
        return {'HTTP 状态': status, '读取状态': 'HTTP 请求失败'}
    except HTTPException as error:
        raise ValueError(f'读取脚本响应失败。{error}') from error
    return describe_script(data, status)


def describe_script(data, status):
    metadata = {'来源': '在线脚本' if status is not None else '本地脚本',
                '读取状态': '已读取', 'SHA256': fingerprint(data), '字节数': len(data)}
    if status is not None:
        metadata['HTTP 状态'] = status
    try:
        text = data.decode('utf-8-sig').lstrip()
    except UnicodeDecodeError:
        metadata['读取状态'] = '正文不是 UTF-8 文本'
        return metadata
    if not text:
        metadata['读取状态'] = '正文为空'
    elif re.match(r'<!doctype\s+html\b|<(?:html|head|body)\b', text, re.IGNORECASE):
        metadata['读取状态'] = '返回 HTML 页面'
    return metadata


def ext_argument(value, base):
    if isinstance(value, str):
        if base and remote(base):
            return re.sub(r'(^|["' + "'" + r']|\$\$\$)(\.\.?/)',
                          lambda match: match[1] + urljoin(base, match[2]), value)
        if value.startswith(('./', '../')) and not value.lstrip().startswith(('{', '[')):
            return resolve(base, value)
        return value
    if isinstance(value, dict):
        return {key: ext_argument(item, base) for key, item in value.items()}
    if isinstance(value, list):
        return [ext_argument(item, base) for item in value]
    return value



if __name__ == '__main__' and sys.argv[1:] == ['--http-input']:
    http_worker()

