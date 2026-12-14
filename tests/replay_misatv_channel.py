"""Replay a MisaTV JAR channel using an existing Windows TVBoxCore DLL."""

import argparse
import ctypes as c
import json
import re
import subprocess
import sys
import time
from pathlib import Path
from urllib.error import HTTPError, URLError
from urllib.parse import parse_qsl, urlsplit
from urllib.request import Request, urlopen


class ProxyResponse(c.Structure):
    _fields_ = [('status', c.c_int), ('mime', c.c_char_p), ('headers', c.c_char_p),
                ('body', c.c_void_p), ('length', c.c_size_t)]


def subscription(text, *, strict=True):
    quoted = r'"(?:\\.|[^"\\])*"'
    clean = re.sub(quoted + r'|//[^\r\n]*|/\*[\s\S]*?\*/',
                   lambda match: match[0] if match[0].startswith('"') else '', text)
    clean = re.sub(quoted + r'|,(?=\s*[}\]])',
                   lambda match: match[0] if match[0].startswith('"') else '', clean)
    return json.loads(clean, strict=strict)


def site_config(prefs_path, key, jar):
    prefs = json.loads(prefs_path.read_text(encoding='utf-8-sig'))
    profiles = json.loads(prefs['flutter.kniephos.profiles'])
    active = prefs.get('flutter.kniephos.activeProfile')
    for profile in sorted(profiles, key=lambda profile: profile.get('id') != active):
        for site in subscription(profile['rawJson']).get('sites', []):
            if not isinstance(site, dict) or site.get('key') != key:
                continue
            if site.get('type') != 3 or not isinstance(site.get('api'), str):
                raise ValueError(f'{key}: expected a type 3 JAR Spider')
            name = site['api'].strip().split('?', 1)[0].removeprefix('csp_')
            if '.' not in name:
                name = 'com.github.catvod.spider.' + name
            ext = site.get('ext')
            if ext is None:
                ext = ''
            elif not isinstance(ext, str):
                ext = json.dumps(ext, ensure_ascii=False, separators=(',', ':'))
            return name, {
                'spider': str(jar),
                'sites': [dict(key='spider', type=3, api='csp_' + name, ext=ext,
                               searchable=site.get('searchable', 1))],
            }
    raise ValueError(f'{key}: channel key not found')


def sweep(args, dll, jar):
    prefs = json.loads(args.preferences.read_text(encoding='utf-8-sig'))
    profiles = json.loads(prefs['flutter.kniephos.profiles'])
    profile = next(profile for profile in profiles if profile['id'] == prefs['flutter.kniephos.activeProfile'])
    sites = subscription(profile['rawJson'])['sites']
    if args.log_dir:
        args.log_dir.mkdir(parents=True, exist_ok=True)
    passed = True
    for index, site in enumerate(sites, 1):
        key = site['key']
        print(f'[{index:02d}/{len(sites)}] {key}', flush=True)
        if site.get('type') != 3 or not site.get('api', '').strip().startswith('csp_'):
            print('Requires its MisaTV host runtime', flush=True)
            passed = False
            continue
        cmd = [sys.executable, '-u', str(Path(__file__).resolve()), str(dll), str(jar),
               str(args.preferences), key, '--keyword', args.keyword or '地球']
        if args.log_dir:
            cmd += ['--debug-log', str(args.log_dir / f'channel-{index:02d}.log')]
        if args.check_proxy:
            cmd.append('--check-proxy')
        if args.check_media:
            cmd.append('--check-media')
        try:
            result = subprocess.run(cmd, timeout=args.timeout)
            passed = passed and result.returncode == 0
            if result.returncode not in (0, 1):
                print(f'Probe exited with code {result.returncode}', flush=True)
        except subprocess.TimeoutExpired:
            print(f'Probe timed out after {args.timeout:g} seconds', flush=True)
            passed = False
    return 0 if passed else 1


def probe_media(url, headers):
    if not isinstance(url, str):
        print(f'media probe skipped: URL value is {type(url).__name__}')
        return False
    parts = urlsplit(url)
    if parts.scheme not in ('http', 'https') or not parts.hostname:
        print(f'media probe skipped: scheme={parts.scheme or "none"}, host={parts.hostname or "none"}')
        return False

    request_headers = {}
    if isinstance(headers, str):
        try:
            headers = json.loads(headers)
        except json.JSONDecodeError:
            headers = {}
    if isinstance(headers, dict):
        request_headers = {str(key): str(value) for key, value in headers.items()}
    request_headers['Range'] = 'bytes=0-0'
    request = Request(url, headers=request_headers)
    try:
        with urlopen(request, timeout=15) as response:
            data = response.read(1)
            content_type = response.headers.get('Content-Type', '')
            content_range = response.headers.get('Content-Range', '')
            print(f'media probe: HTTP {response.status}, {len(data)} bytes, '
                  f'type={content_type or "unknown"}, range={content_range or "none"}')
            return 200 <= response.status < 300 and bool(data)
    except HTTPError as error:
        print(f'media probe failed: HTTP {error.code}')
    except URLError as error:
        print(f'media probe failed: {parts.hostname}, {type(error.reason).__name__}: {error.reason}')
    except (TimeoutError, OSError, ValueError) as error:
        print(f'media probe failed: {parts.hostname}, {type(error).__name__}: {error}')
    return False


def probe_media_candidates(url, headers):
    candidates = url if isinstance(url, list) else [url]
    print(f'playerContent URL candidates: {len(candidates)} ('
          f'{", ".join(type(candidate).__name__ for candidate in candidates)})')
    for candidate in candidates:
        candidate_url = candidate.get('url') if isinstance(candidate, dict) else candidate
        if probe_media(candidate_url, headers):
            return True
    return False


def playback_proxy_params(url):
    url = re.split(r'@[A-Za-z0-9-]+=', url.strip(), maxsplit=1)[0]
    if url.startswith('proxy://'):
        query = url[len('proxy://'):].lstrip('?')
    else:
        parsed = urlsplit(url)
        if parsed.hostname not in ('127.0.0.1', 'localhost') or parsed.path != '/proxy':
            return None
        query = parsed.query
    params = dict(parse_qsl(query, keep_blank_values=True))
    return params if params.get('do') else None


def probe_playback_proxy(proxy, engine, last_error, candidates):
    matched = False
    passed = True
    for candidate in candidates if isinstance(candidates, list) else [candidates]:
        url = candidate.get('url') if isinstance(candidate, dict) else candidate
        if not isinstance(url, str):
            continue
        params = playback_proxy_params(url)
        if params is None:
            continue
        matched = True
        response = ProxyResponse()
        params['range'] = 'bytes=0-65535'
        result = proxy(engine, b'spider', json.dumps(params).encode(), c.byref(response))
        if result:
            print('playback proxy failed:', (last_error(engine) or b'').decode('utf-8', errors='replace'))
            passed = False
        else:
            mime = (response.mime or b'').decode('utf-8', errors='replace')
            print(f'playback proxy: HTTP {response.status}, {response.length} bytes, type={mime or "unknown"}')
            passed = passed and 200 <= response.status < 300 and response.length > 0
    if not matched:
        print('playback proxy: no proxy candidate')
    return passed if matched else None


def replay(dll, config, debug, keyword=None, check_proxy=False, check_media=False):
    lib = c.CDLL(str(dll))
    handle, string, integer = c.c_void_p, c.c_char_p, c.c_int

    def bind(name, result, *params):
        function = getattr(lib, 'tvbox_' + name)
        function.restype, function.argtypes = result, params
        return function

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    set_option = bind('set_option', integer, handle, string, string)
    load = bind('load_config', integer, handle, string)
    home = bind('home_content', string, handle, string, integer)
    home_video = bind('home_video_content', string, handle, string)
    search = bind('search_content_ex', string, handle, string, string, integer, string)
    category = bind('category_content', string, handle, string, string, string, integer, string)
    detail = bind('detail_content', string, handle, string, string)
    player = bind('player_content_ex', string, handle, string, string, string, string)
    proxy = bind('playback_proxy', integer, handle, string, string, c.POINTER(ProxyResponse))
    last_error = bind('last_error', string, handle)
    engine = create()
    if not engine:
        raise RuntimeError('tvbox_create returned NULL')

    def safe_error():
        message = (last_error(engine) or b'').decode('utf-8', errors='replace')
        ext = config['sites'][0]['ext']
        if ext:
            message = message.replace(ext, '<ext>')
        return re.sub(r'https?://\S+', '<URL>', message)

    def read_result(stage, result):
        if not result:
            print(f'{stage} failed: {safe_error() or "empty response"}')
            return {}
        try:
            document = json.loads(result)
        except (UnicodeDecodeError, json.JSONDecodeError):
            print(f'{stage} failed: invalid JSON')
            return {}
        if not isinstance(document, dict):
            print(f'{stage} failed: expected a JSON object')
            return {}
        print(f'{stage}: {len(result)} bytes, {len(document.get("class") or [])} classes, '
              f'{len(document.get("list") or [])} items')
        return document

    try:
        if debug is not None:
            set_option(engine, b'log_file', str(debug).encode())
            set_option(engine, b'log_level', b'debug')
        start = time.perf_counter()
        code = load(engine, json.dumps(config, ensure_ascii=False).encode())
        print(f'load_config={code} ({(time.perf_counter() - start) * 1000:.0f} ms)')
        if code:
            print(safe_error())
            return False
        document = read_result('homeContent', home(engine, b'spider', 1))
        classes = document.get('class') or []
        if keyword is None:
            return bool(document.get('list') or classes)

        def leaf(item):
            return (isinstance(item, dict) and item.get('vod_id') and
                    str(item.get('vod_tag', '')).strip().lower() not in ('1', 'folder'))

        home_items = document.get('list') or []
        if document and not home_items:
            home_items = read_result('homeVideoContent', home_video(engine, b'spider')).get('list') or []
        category_items = []
        type_id = classes[0].get('type_id') if classes and isinstance(classes[0], dict) else None
        for depth in range(3):
            if type_id is None:
                break
            category_result = read_result(
                f'categoryContent[{depth + 1}]',
                category(engine, b'spider', str(type_id).encode(), b'1', 1, b'{}'),
            )
            category_items = category_result.get('list') or []
            if not category_items or any(map(leaf, category_items)):
                break
            first = category_items[0]
            type_id = first.get('vod_id') if isinstance(first, dict) else None
        search_items = []
        if keyword and config['sites'][0].get('searchable', 1):
            search_items = read_result(
                'searchContent', search(engine, b'spider', keyword.encode(), 0, b'1'),
            ).get('list') or []
        movie_id = next((item['vod_id'] for item in search_items + home_items + category_items if leaf(item)), None)
        if movie_id is None:
            print('detailContent pending: no returned item ID')
            return False
        details = read_result('detailContent', detail(engine, b'spider', str(movie_id).encode()))
        if not details.get('list') or not isinstance(details['list'][0], dict):
            return False
        item = details['list'][0]
        flag_groups = str(item.get('vod_play_from') or '').split('$$$')
        episode_groups = str(item.get('vod_play_url') or '').split('$$$')
        for flag, episodes in zip(flag_groups, episode_groups):
            episode = next((entry.split('$', 1)[1] for entry in episodes.split('#') if '$' in entry), '')
            if not flag or not episode:
                continue
            playback = read_result('playerContent', player(engine, b'spider', flag.encode(), episode.encode(), b''))
            url = playback.get('url')
            print(f'playerContent URL present: {bool(url)}')
            if not url:
                message = playback.get('msg') or playback.get('message')
                if isinstance(message, str):
                    print('playerContent status: ' + re.sub(r'https?://\S+', '<URL>', message)[:200])
            proxy_success = probe_playback_proxy(proxy, engine, last_error, url) if url and check_proxy else None
            if proxy_success is False:
                continue
            if url and check_media and proxy_success is None and not probe_media_candidates(
                    url, playback.get('header') or playback.get('headers')):
                continue
            if url:
                return True
        return False
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path)
    parser.add_argument('jar', type=Path)
    parser.add_argument('preferences', type=Path)
    parser.add_argument('key', nargs='*')
    parser.add_argument('--all', action='store_true', help='Probe the active subscription in order')
    parser.add_argument('--timeout', type=float, default=60, help='Seconds per site when using --all')
    parser.add_argument('--log-dir', type=Path, help='Directory for per-site debug logs with --all')
    parser.add_argument('--debug-log', type=Path)
    parser.add_argument('--keyword', help='Also probe category, detail and playback. An empty string skips search')
    parser.add_argument('--check-proxy', action='store_true', help='Fetch a loopback Spider playback response')
    parser.add_argument('--check-media', action='store_true', help='Fetch one media byte using an HTTP Range request')
    args = parser.parse_args()
    if args.all == bool(args.key):
        parser.error('provide channel keys or --all')
    if args.timeout <= 0:
        parser.error('--timeout must be positive')
    dll = args.dll.resolve(strict=True)
    jar = args.jar.resolve(strict=True)
    if args.all:
        return sweep(args, dll, jar)
    passed = True
    for key in args.key:
        name, config = site_config(args.preferences, key, jar)
        print(f'{key} [{name}]', flush=True)
        if not replay(dll, config, args.debug_log, args.keyword, args.check_proxy, args.check_media):
            passed = False
    return 0 if passed else 1


if __name__ == '__main__':
    raise SystemExit(main())
