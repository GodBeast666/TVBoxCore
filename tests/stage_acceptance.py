"""Pinned native channel checks. No media download; player PASS means URL returned."""
import argparse
from collections import Counter
from contextlib import closing
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile
import time
from urllib.parse import urlsplit

from analyze_source import (declared_episodes, detail_samples, first_ids, folder_detail_samples,
                            item_is_folder, rejected_catalog_status, scrub)
from source_json import encode_json
from source_playback import playback_failure, playback_url, stream_url
from source_probe_runtime import Session

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'build/source-analysis/iyouhun-goal'
STAGES = ('load', 'init', 'home', 'category', 'search', 'detail', 'player')
STATUSES = ('PASS', 'FAIL', 'NOT RUN')
AOWU = 'b9fe566931b91742031fedf10b75efafa67889cf35e2ee245ad8707a0d6dc6f0'
NANFENG = '320157a78dcfb1c15f08fed8dc958e3681227bc2ec91d0e53539fc011584f942'
ZHENXIN = '1ae0d1a3f2e742d3186651e1fb3188c0db41513dfd13df847f4423e16353d175'
COMPANION = '091e6599a9a3dc6d51a39e4a4f760bf630b9a20650660a799895b761737fd77a'
PINS = {
    166: ('csp_DoubanAmns', AOWU),
    207: ('csp_DMxiguaAmns', AOWU),
    345: ('csp_TgYunDouBanPan', NANFENG),
    # Keep both Jianpian carriers: their JNI constructor layouts differ.
    359: ('csp_Jianpian', NANFENG),
    366: ('csp_BiliFilm', NANFENG),
    419: ('csp_HuaJuan', NANFENG),
    420: ('csp_kongbai', NANFENG),
    421: ('csp_kongbai', NANFENG),
    426: ('csp_Star2', NANFENG),
    429: ('csp_网盘集合', NANFENG),
    495: ('csp_Jpys', ZHENXIN),
    520: ('csp_Jianpian', ZHENXIN),
    75: ('csp_Bili', 'e1558868207ffcae7f2fb9f0cd5c4190176a679034ef08630ff299f03745cf0f'),
}


def digest(text):
    return sha256(text.encode()).hexdigest()


def copy_pinned(source, dest, expected):
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, dest)
    if sha256(dest.read_bytes()).hexdigest() != expected:
        raise ValueError('JAR SHA-256 mismatch')


def add_network_options(parser):
    parser.add_argument('--network', default='unspecified', help='Report label only')
    parser.add_argument('--direct', action='store_true', help='Request direct connections in WinHTTP workers only')


def network_metadata(args):
    return dict(network=args.network, with_companion=args.with_companion,
                winhttp_direct_requested=args.direct or os.environ.get('TVBOX_WINHTTP_DIRECT') == '1')


def native_session(command, work, args):
    overrides = {'TVBOX_WINHTTP_DIRECT': '1'} if args.direct else {}
    return Session(command, Path(os.devnull), cwd=work, env_overrides=overrides)


def report(data, path):
    counts = Counter()
    lines = ['| index | API | ' + ' | '.join(STAGES) + ' |', '|---' * (2 + len(STAGES)) + '|']
    for row in data['rows']:
        cells = []
        for name in STAGES:
            stage = row['stages'].get(name, {})
            status = stage.get('status', 'NOT RUN')
            if status not in STATUSES:
                raise ValueError(f'Unknown stage status: {status}')
            counts[status] += 1
            cell = status
            if 'rows' in stage:
                cell += f" ({stage['rows']})"
            if name == 'home' and (extra := stage.get('home_video')):
                cell += f" [推荐 {extra['status']} {extra.get('rows', '—')}]"
            if name == 'detail' and len(stage.get('samples', [])) > 1:
                cell += f" (samples={len(stage['samples'])})"
            if name == 'player' and status == 'PASS' and stage.get('scheme'):
                cell += f" ({stage['scheme']}, parse={stage.get('parse')})"
                if stage.get('resolution_required'):
                    cell += ' [需解析]'
            if stage.get('rate_limited'):
                cell += ' [HTTP 429]'
            elif stage.get('rejected_http'):
                cell += f" [HTTP {stage['rejected_http']}]"
            if name == 'init' and status == 'PASS':
                cell += '*'
            cells.append(cell)
        lines.append(f"| {row['index']} | {row['api']} | " + ' | '.join(cells) + ' |')
    totals = {s: counts[s] for s in STATUSES}
    result = dict(data, totals=totals)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n', 'utf8')
    title = ' / '.join(f'{key} {n}' for key, n in totals.items())
    header = [f'# {title}', '', f"DLL: {data['dll_sha256']}",
              f"Network: {data.get('network', 'unspecified')}", '']
    if 'winhttp_direct_requested' in data:
        mode = 'direct requested' if data['winhttp_direct_requested'] else 'system default'
        header.extend([f"WinHTTP: {mode} / supplemental DEX requested: {data.get('with_companion', 'unspecified')}", ''])
    notes = ['', '* init 由单站 load_config 成功推定。搜索 0 条仅表示接口返回空列表。',
             'player 仅检查返回 URL，不代表媒体可达。附加 DEX、请求头名称及各阶段详情见配套 JSON。']
    path.with_suffix('.md').write_text('\n'.join(header + lines + notes) + '\n', 'utf8')
    return totals


def identified_rows(doc, field='list', key='vod_id'):
    rows = doc.get(field) if isinstance(doc, dict) else None
    if not isinstance(rows, list):
        return []
    return [x for x in rows if isinstance(x, dict) and type(x.get(key)) in (str, int)
            and str(x[key]).strip()]


def ids(doc, field='list', key='vod_id'):
    return [str(x[key]) for x in identified_rows(doc, field, key)]


def transport_events(lines):
    """Allowlist only timings, error codes and hashes. Never persist log lines."""
    for line in lines:
        if '[http] WinHTTP transport error=' in line:
            event = {'kind': 'transport'}
            phase = re.search(r'\bphase=(connect|send|headers|body)\b', line)
            if phase:
                event['phase'] = phase[1]
        elif '[http] loopback request port=' in line:
            event = {'kind': 'loopback'}
        elif '[http] WinHTTP response headers status=' in line:
            event = {'kind': 'headers'}
        elif '[net_crypto] OkHttp ' in line and 'endpoint=' in line:
            event = {'kind': 'okhttp'}
            endpoint = re.search(r'endpoint=(\S+)', line)
            if endpoint:
                event['authority_sha256'] = digest(endpoint[1])
            # HTTP 200 can carry an application error. Exclude message text.
            meta = re.search(r'\bresponse_meta=(\S+)', line)
            if meta:
                code = re.search(r'(?:^|,)code=(-?\d{1,10})(?:,|$)', meta[1])
                if code:
                    event['response_code'] = int(code[1])
        elif '[http] WinHTTP timing ' in line:
            event = {'kind': 'timing'}
        else:
            continue
        for key, value in re.findall(r'\b(error|port|configured|status|response_bytes|elapsed_ms|'
                                     r'connect_ms|write_ms|read_ms|dns_ms|tcp_ms|proxy_ms|send_ms|'
                                     r'headers_ms|tls[123]_ms|tunnel_ms|pre_resolve_ms|secure|resolve_ms)'
                                     r'=(\d+(?:\.\d+)?)\b', line):
            event[key] = float(value) if '.' in value else int(value)
        for key, value in re.findall(r'\b(path_sha256|response_sha256|host_sha256)=([0-9a-f]{64})\b', line):
            event[key] = value
        yield event


_PROPAGATED = re.compile(
    r'\[interp\] ((?:payload/)?[\w.-]{1,128}): (L[\w$/]+;->[\w$<>]+\([\w$/;\[]*\)[\w$/;\[]+) '
    r'propagated (L[\w$/]+;) at (\d{1,10}) detail=')


_BUILTIN_GAP = re.compile(
    r'\[interp\] 未实现的内置方法：(L[\w$/]+;->[\w$<>]+\([\w$/;\[]*\)[\w$/;\[]+)\s*$')


def trace_events(lines, frames, gaps=None):
    """Keep bounded method signatures, never arguments or exception messages."""
    for line in lines:
        if gaps is not None and '未实现的内置方法：' in line and len(gaps) < 32:
            match = _BUILTIN_GAP.search(line)
            if match and len(match[1]) <= 512 and match[1] not in gaps:
                gaps.append(match[1])
        if '[interp]' in line and ' propagated ' in line and len(frames) < 16:
            match = _PROPAGATED.search(line)
            if match:
                dex, method, exception, pc = match.groups()
                frames.append(dict(dex=dex, method=method, exception=exception, pc=int(pc)))
        yield line


def titles(doc):
    return [scrub(x.get('vod_name') or '') for x in identified_rows(doc)]


def warm_args(config, work, trace):
    opts = {'android_package_name': 'com.fongmi.android.tv', 'proxy_port': 9978, 'proxy_probe_port': 9978,
            'public_playback_fallback': '1', 'normalize_catalog_json': '1'}
    return [config, str(trace) if trace else None, 45000, str(work / 'cache'),
            'debug' if trace else 'error', None, opts]


def probe_title_search(session, pages, row, timeout):
    """Separate positive control. Never use these results as primary matches or detail inputs."""
    search = row['stages'].get('search', {})
    if str(row.get('searchable')) == '0' or search.get('rows'):
        return
    for page in pages:
        for item in identified_rows(page):
            name = item.get('vod_name')
            if not isinstance(name, str) or item_is_folder(item) or '://' in name:
                continue
            word = re.search(r'[\u4e00-\u9fff]{2,8}|\b[A-Za-z]{3,20}\b', name)
            if not word or word[0].casefold() == row['keyword'].casefold():
                continue
            keyword = word[0]
            results = row['title_search'] = dict(keyword_sha256=digest(keyword), page='1', calls=[])
            for quick in (0, 1):
                call = dict(quick=quick, status='FAIL')
                results['calls'].append(call)
                try:
                    ok, raw = session.call('searchContent', [keyword, quick, '1'], timeout)
                    if not ok:
                        continue
                    hits = identified_rows(json.loads(raw))
                    call.update(rows=len(hits), title_hits=sum(
                        keyword.casefold() in str(hit.get('vod_name') or '').casefold() for hit in hits),
                        same_id=any(str(hit['vod_id']) == str(item['vod_id']) for hit in hits))
                    if call['title_hits'] or call['same_id']:
                        call['status'] = 'PASS'
                except (OSError, RuntimeError, TimeoutError):
                    call['error'] = 'Worker unavailable'
                    return
                except (ValueError, TypeError):
                    call['error'] = 'Invalid response'
            return


def run_stages(session, config, work, row, timeout, trace=None, *, all_categories=False, catalog=False,
               title_search=False):
    pages = []
    run_primary_stages(session, config, work, row, timeout, trace, all_categories, catalog, pages)
    if (title_search and 'search' in row['stages'] and
            not any(s.get('rate_limited') for s in row['stages'].values())):
        probe_title_search(session, pages, row, timeout)


def run_primary_stages(session, config, work, row, timeout, trace, all_categories, catalog, pages):
    stages = row['stages']
    log_offset = 0

    def empty_catalog(result, fallback, *, call=None):
        calls = result.get('network_calls', ())
        if call is not None:
            calls = calls[call:call + 1]
        rejected = rejected_catalog_status(event.get('status') for events in calls
                                           for event in events if event['kind'] == 'okhttp')
        if rejected:
            return dict(rejected_http=rejected, error=f'{fallback} after HTTP {rejected}')
        return dict(error=fallback)

    def request(stage, method, args, *, result=None):
        nonlocal log_offset
        start = time.perf_counter()
        if result is None:
            result = stages.setdefault(stage, {'status': 'FAIL'})
        try:
            ok, raw = session.call(method, args, timeout)
        except TimeoutError:
            result['error'] = f'{method} timeout ({timeout:g}s)'
            raise
        finally:
            result['ms'] = round(result.get('ms', 0) + (time.perf_counter() - start) * 1000, 1)
            if trace and trace.exists():
                with trace.open(encoding='utf8', errors='replace') as log:
                    log.seek(log_offset)
                    frames = []
                    gaps = []
                    events = list(transport_events(trace_events(log, frames, gaps)))
                    if gaps:
                        result.setdefault('builtin_gaps', []).append(
                            dict(call=len(result.get('network_calls', [])) + 1, methods=gaps))
                    if frames:
                        result.setdefault('propagations', []).append(
                            dict(call=len(result.get('network_calls', [])) + 1, frames=frames))
                    log_offset = log.tell()
                result.setdefault('network_calls', []).append(events)
                if any(event.get('status') == 429 for event in events):
                    result['rate_limited'] = True
        if not ok:
            result['error'] = scrub(re.sub(r'<target https?://[^>]*>', '<URL>', str(raw)))
            return None
        if stage == 'load':
            return True
        if isinstance(raw, str) and not raw.strip():
            result['error'] = f'{method} returned an empty string'
            return None
        try:
            doc = json.loads(raw)
        except ValueError:
            doc = None
        if not isinstance(doc, dict):
            result['error'] = 'Invalid JSON object'
            return None
        return doc

    if not request('load', '__warm__', warm_args(config, work, trace)):
        return
    stages['load']['status'] = 'PASS'
    stages['init'] = dict(status='PASS', inferred_from='load_config')
    home = request('home', 'homeContent', [1])
    if home and home.get('tvbox_catalog_repair') == 'extra_closing_brace':
        stages['home']['catalog_repair'] = 'extra_closing_brace'
    classes = identified_rows(home, 'class', 'type_id')
    tids = [str(x['type_id']) for x in classes]
    if tids or ids(home):
        stages['home'].update(status='PASS', classes=len(tids), rows=len(ids(home)))
    elif home is not None:
        stages['home'].update(empty_catalog(stages['home'], 'No category or video IDs'))
    if catalog:
        all_categories = True
        stages['home']['titles'] = titles(home)
    video = None
    # A parsed but empty home can still expose an independent recommendation feed.
    # Never infer category success from it, or retry a rate-limited endpoint.
    if (home is not None and not ids(home) and (all_categories or not tids)
            and not stages['home'].get('rate_limited')):
        extra = stages['home']['home_video'] = {'status': 'FAIL'}
        video = request('home_video', 'homeVideoContent', [], result=extra)
        if video is not None and isinstance(video.get('list'), list):
            found = ids(video)
            extra.update(rows=len(found), ids_sha256=digest(encode_json(found)))
            if found:
                extra['status'] = 'PASS'
            else:
                extra.update(empty_catalog(extra, 'No video IDs'))
        elif video is not None:
            extra['error'] = 'Missing or invalid recommendation list'

    items, samples = [], []
    for n, tid in enumerate(tids if all_categories else tids[:2]):
        call = len(stages.get('category', {}).get('network_calls', ()))
        doc = request('category', 'categoryContent', [tid, '1', 1, '{}'])
        pages.append(doc)
        found = ids(doc)
        sample = dict(tid_sha256=digest(tid), rows=len(found), ids_sha256=digest(encode_json(found)))
        if catalog:
            sample.update(name=scrub(classes[n].get('type_name') or ''), titles=titles(doc))
        if doc is None:
            sample['error'] = stages['category'].get('error', 'Invalid category response')
        elif not found:
            sample.update(empty_catalog(stages['category'], 'No video IDs', call=call))
        samples.append(sample)
        items.extend(found)
    if samples:
        ok = sum(bool(x['rows']) for x in samples)
        stages['category'].update(status='PASS' if ok == len(samples) else 'FAIL', rows=len(items),
                                  tested=len(samples), ok=ok, samples=samples)
        if ok != len(samples):
            stages['category'].setdefault('error', 'One or more categories returned no video IDs')
            if all(sample.get('rejected_http') for sample in samples):
                stages['category']['rejected_http'] = samples[-1]['rejected_http']

    search = request('search', 'searchContent', [row['keyword'], row['quick'], row['page']])
    matches = ids(search)
    rejected = rejected_catalog_status(event.get('status') for call in stages['search'].get('network_calls', [])
                                       for event in call if event['kind'] == 'okhttp')
    if search is not None and search.get('list') == [] and rejected:
        stages['search'].update(status='FAIL', rows=0, rejected_http=rejected,
                                error=f'Empty search after HTTP {rejected}')
    elif search is not None and isinstance(search.get('list'), list):
        stages['search'].update(status='PASS', rows=len(search['list']), business_empty=not search['list'],
                                ids_sha256=digest(encode_json(matches)))
    elif search is not None:
        stages['search']['error'] = 'Missing or invalid search list'
    sources = [('category', page, None) for page in pages]
    sources.extend([('search', search, None), ('home_video', video, None), ('home', home, None)])
    candidates = detail_samples(sources)
    if not candidates and (items or matches or ids(home) or ids(video)):
        def read_folder(folder, depth):
            sample = dict(status='FAIL', tid_sha256=digest(folder), depth=depth)
            category = stages.setdefault('category', {'status': 'NOT RUN'})
            category.setdefault('folder_samples', []).append(sample)
            page = request('category', 'categoryContent', [folder, '1', 1, '{}'], result=sample)
            if page is not None and isinstance(page.get('list'), list):
                sample.update(rows=len(ids(page)), leaves=len(list(first_ids([page], 'list', 'vod_id', leaf=True))))
                if sample['rows']:
                    sample['status'] = 'PASS'
                else:
                    sample.update(empty_catalog(sample, 'No child IDs'))
            else:
                sample.setdefault('error', 'Missing or invalid folder list')
            return page

        rows = (item for _, doc, _ in sources for item in identified_rows(doc))
        candidates = folder_detail_samples(rows, read_folder, tids[:len(samples)])
    result = dict(status='FAIL', samples=[])
    for selected, _, source in candidates:
        stages['detail'] = result
        # Accumulate time and trace at stage level, preserving each sample's outcome.
        result.pop('error', None)
        result.update(id_sha256=digest(selected), source=source)
        sample = dict(status='FAIL', id_sha256=result['id_sha256'], source=source)
        result['samples'].append(sample)
        try:
            detail = request('detail', 'detailContent', [selected])
        except TimeoutError:
            sample['error'] = result['error']
            raise
        episodes = declared_episodes(detail)
        sample.update(episodes=len(episodes), lines=len({x.line for x in episodes}))
        if episodes:
            sample['status'] = 'PASS'
            result.update(sample)
            break
        sample['error'] = result.setdefault('error', 'No episodes')
        bad_leaf = source == 'folder' and 'Ljava/lang/ArrayIndexOutOfBoundsException;' in sample['error']
        if (detail is None and not bad_leaf) or result.get('rate_limited'):
            return
    else:
        if not result['samples']:
            stages['detail'] = dict(status='NOT RUN', reason='No non-folder video ID in sampled pages')
        return
    # Try distinct lines first. Three consecutive episodes can all use the same provider.
    first_by_line = {}
    for i, episode in enumerate(episodes):
        first_by_line.setdefault(episode.line, i)
        if len(first_by_line) == 3:
            break
    picks = list(first_by_line.values())
    picks.extend(i for i in range(min(3, len(episodes))) if i not in picks)
    for n, i in enumerate(picks[:3], 1):
        if stages.get('player', {}).get('rate_limited'):
            break
        ep = episodes[i]
        stages.setdefault('player', {'status': 'FAIL'})['lines_tested'] = min(n, len(first_by_line))
        player = request('player', 'playerContent', [ep.line, ep.id, '']) or {}
        stages['player'].update(attempts=n, episode_sha256=digest(ep.id))
        url = playback_url(player)
        stages['player']['url_type'] = type(player.get('url')).__name__
        if not isinstance(url, str) or not url.strip():
            continue
        headers = player.get('header') or player.get('headers')
        if isinstance(headers, str):
            try:
                headers = json.loads(headers)
            except ValueError:
                headers = None
        try:
            parts = urlsplit(url)
            if parts.scheme in ('http', 'https'):
                parts = stream_url(url)
                if parts.port == 0:
                    continue
        except ValueError:
            continue
        if not parts.scheme:
            continue
        stages['player'].pop('error', None)
        if (player.get('tvbox_resolver') == 'bili_progressive' and
                player.get('tvbox_original_error') == 'loopback_connect_timeout'):
            stages['player'].update(resolver='bili_progressive', original_error='loopback_connect_timeout')
        # Historical PASS counts returned URLs, not whether a player can open them.
        # Reuse the analyzer's stricter classification separately (including jx).
        reason = playback_failure(player)
        if reason:
            stages['player']['resolution_required'] = reason
        stages['player'].update(status='PASS', line=scrub(ep.line), parse=player.get('parse'),
                                url_sha256=digest(url), scheme=parts.scheme, host=parts.hostname,
                                path_sha256=digest(parts.path),
                                header_names=sorted(headers) if isinstance(headers, dict) else [])
        return
    stages['player'].setdefault('error', 'No URL')


def entry_metadata(index, pins):
    api, pin = pins[index]
    return dict(index=index, api=api, jar_sha256=pin, stages={}, companion_sha256=None,
                keyword='地球' if index == 75 else '流浪地球', page='1', quick=0 if index == 75 else 1)


def prepare_entry(row, site, args, work):
    api, pin = row['api'], row['jar_sha256']
    if site.get('api') != api:
        raise ValueError('Inventory API mismatch')
    row['searchable'] = site.get('searchable')
    jar = work / f'{pin}.jar'
    copy_pinned(args.base / 'full-load-cache-1' / pin / jar.name, jar, pin)
    if args.with_companion and pin == AOWU:
        copy_pinned(args.base / 'amns-reference/root/data/local/tmp/awdatabase.db',
                    work / 'payload-dex' / jar.name, COMPANION)
        row['companion_sha256'] = COMPANION
    entry = {k: site[k] for k in ('key', 'name', 'searchable', 'quickSearch', 'changeable') if k in site}
    ext = site.get('ext')
    ext = '' if ext is None else ext if isinstance(ext, str) else encode_json(ext)
    row['ext_sha256'] = digest(ext)
    entry.update(type=3, api=api, ext=ext)
    config = {'spider': str(jar), 'sites': [entry]}
    command = [sys.executable, '-B', '-S', Path(__file__).with_name('source_probe_runtime.py'), args.dll]
    return config, command


def run_entry(index, site, args, work, *, pins=PINS):
    row = entry_metadata(index, pins)
    try:
        config, command = prepare_entry(row, site, args, work)
        with tempfile.TemporaryDirectory() as temp, closing(native_session(command, work, args)) as session:
            session.call('__ready__', [], args.timeout)
            run_stages(session, config, work, row, args.timeout, Path(temp) / 'debug.log' if args.trace else None,
                       all_categories=args.all_categories, catalog=args.catalog,
                       title_search=getattr(args, 'title_search', False))
    except (OSError, RuntimeError, ValueError, TimeoutError) as exc:
        row['error'] = scrub(exc)
        if not row['stages']:
            row['stages']['load'] = {'status': 'FAIL', 'note': 'preflight/worker'}
    row['stages'] = {stage: row['stages'].get(stage, {'status': 'NOT RUN'}) for stage in STAGES}
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path, nargs='?', default=ROOT / 'build/oneclick-release/bin/TVBoxCore.dll')
    parser.add_argument('out', type=Path, nargs='?')
    parser.add_argument('--base', type=Path, default=BASE)
    parser.add_argument('--index', nargs='+', type=int, choices=PINS, default=[75, 166, 207, 520])
    add_network_options(parser)
    parser.add_argument('--trace', action='store_true', help='Include per-call redacted transport observations')
    parser.add_argument('--all-categories', action='store_true',
                        help='Check page one of every declared category and check homeVideoContent for empty homes')
    parser.add_argument('--title-search', action='store_true', help='Check a category title after empty searches')
    parser.add_argument('--catalog', action='store_true', help='Include all category names and first-page titles')
    parser.add_argument('--with-companion', action='store_true', help='Include pinned supplemental DEX for 166/207')
    parser.add_argument('--timeout', type=float, default=180, help='Timeout in seconds per C API call')
    parser.add_argument('--summarize', type=Path, help='Recount an existing report without loading a DLL')
    args = parser.parse_args()
    if args.summarize:
        out = args.out or args.summarize.with_suffix('.recount.json')
        if out.resolve() == args.summarize.resolve():
            parser.error('Refusing to overwrite the original report')
        print(report(json.loads(args.summarize.read_text('utf8')), out))
        return 0
    args.dll = args.dll.resolve(strict=True)
    out = (args.out or args.base / 'stage-acceptance' / time.strftime('%Y%m%d-%H%M%S') / 'result.json').resolve()
    if out.exists() or out.with_suffix('.md').exists():
        parser.error('Use a new output path to preserve existing evidence')
    out.parent.mkdir(parents=True, exist_ok=True)
    inventory = json.loads((args.base / 'd1-coverage/raw/iyouhun-sites-raw.json').read_text('utf8'))
    sites = {c['index']: c.get('site') or {} for c in inventory['channels']}
    data = dict(dll_sha256=sha256(args.dll.read_bytes()).hexdigest().upper(), **network_metadata(args),
                generated_at=time.strftime('%Y-%m-%d %H:%M:%S'), rows=[])
    for index in args.index:
        work = Path(tempfile.mkdtemp(prefix=f'entry-{index}-', dir=out.parent))
        row = run_entry(index, sites.get(index, {}), args, work)
        data['rows'].append(row)
        totals = report(data, out)
        print(index, row['api'], [v['status'] for v in row['stages'].values()], flush=True)
    print(totals)
    return int(bool(totals['FAIL'] or totals['NOT RUN']))


if __name__ == '__main__':
    sys.exit(main())
