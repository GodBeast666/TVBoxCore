"""Native playback regression: no player launch, and no writes to cloud storage."""
from __future__ import annotations

import argparse
import json
import re
import tempfile
import time
from pathlib import Path
from types import SimpleNamespace
from urllib.error import HTTPError
from urllib.parse import urljoin, urlsplit
from urllib.request import ProxyHandler, Request, build_opener

import analyze_source as analyzer
from analyze_source_gui import AnalyzerWindow
from source_analyzer_settings import absolutize_settings, read_settings
from source_baidu_throughput import MAX_SUSTAINED_MIB, MIB, measure_range
from source_cloud_transfer import MEDIA, NoRedirect, QuarkTransfer, quark_original_handoff
from source_playback import PlaybackRelay, item_can_play, item_is_folder, positive_media_size

RANGE = re.compile(r'bytes (\d+)-(\d+)/(\d+)', re.ASCII)
CLOUD_LINE = re.compile(r'网盘|夸克|阿里|百度|光鸭|迅雷|quark|aliyun|115|\bUC\b', re.I)
LIMIT = 256 * 1024
CHUNK = 8192


class CatalogReady(Exception):
    pass


def fetch(opener, url, window, timeout):
    headers = {'Range': f'bytes={window}-{window + CHUNK - 1}'} if window is not None else {}
    with opener.open(Request(url, headers=headers), timeout=timeout) as response:
        mime = response.headers.get_content_type()
        data = response.read((LIMIT + 1) if 'mpegurl' in mime or window is None else CHUNK)
        match = RANGE.fullmatch(response.headers.get('Content-Range', ''))
        return {'status': response.status, 'mime': mime, 'bytes': len(data)}, data, (
            tuple(map(int, match.groups())) if match else None)


def media(data, mime):
    if not data or data.lstrip().startswith((b'<', b'{', b'[')):
        return False
    return (mime.startswith(('video/', 'audio/')) or data[4:8] in (b'ftyp', b'styp', b'moof', b'mdat')
            or data.startswith((b'\x1aE\xdf\xa3', b'ID3', b'OggS'))
            or len(data) > 188 and data[0] == data[188] == 0x47)


def valid_range(meta, span, offset, expected_total=None):
    return (meta['status'] == 206 and span is not None and span[0] == offset
            and span[0] <= span[1] < min(span[2], offset + CHUNK)
            and meta['bytes'] == span[1] - span[0] + 1
            and (expected_total is None or span[2] == expected_total))


def media_check(url, timeout):
    opener = build_opener(ProxyHandler({}))
    report = {'first_read': 'failed', 'seek': 'not_executed', 'stage': 'initial_request'}
    try:
        meta, data, span = fetch(opener, url, 0, timeout)
        if data.lstrip(b'\xef\xbb\xbf\r\n ').startswith(b'#EXTM3U'):
            report['format'] = 'hls'
            for depth in range(5):
                report.update(stage='inspect_playlist', playlist_depth=depth)
                if len(data) > LIMIT or not data.lstrip(b'\xef\xbb\xbf\r\n ').startswith(b'#EXTM3U'):
                    break
                lines = [line.strip() for line in data.decode('utf-8-sig').splitlines() if line.strip()]
                entries = [urljoin(url, line) for line in lines if not line.startswith('#')]
                if not entries or any(urlsplit(entry).netloc != urlsplit(url).netloc or
                                      urlsplit(entry).scheme != urlsplit(url).scheme for entry in entries):
                    break
                if any(line.startswith('#EXT-X-STREAM-INF:') for line in lines):
                    report['stage'] = 'variant_playlist'
                    url = entries[0]
                    _, data, _ = fetch(opener, url, None, timeout)
                    continue
                if any(line.startswith('#EXT-X-BYTERANGE:') for line in lines):
                    report['seek'] = 'unsupported_playlist_layout'
                    break
                report['stage'] = 'first_segment'
                first, payload, _ = fetch(opener, entries[0], 0, timeout)
                report['first'] = first
                if media(payload, first['mime']):
                    report['first_read'] = 'passed'
                    if later := next((entry for entry in entries[1:] if entry != entries[0]), None):
                        report.update(seek='failed', stage='later_segment')
                        proof, payload, _ = fetch(opener, later, 0, timeout)
                        report['later_segment'] = proof
                        if media(payload, proof['mime']):
                            report.update(seek='passed_later_hls_segment', stage='complete')
                break
            return report
        report.update(format='file_or_unknown', first=meta, stage='inspect_file')
        if media(data, meta['mime']):
            report['first_read'] = 'passed'
            if not valid_range(meta, span, 0):
                report['seek'] = 'not_verified_range_ignored' if meta['status'] == 200 else 'invalid_initial_range'
            elif span[2] <= CHUNK:
                report['seek'] = 'not_verified_short_file'
            else:
                offset = span[2] // 2
                report.update(seek='failed', stage='nonzero_range')
                proof, _, later_span = fetch(opener, url, offset, timeout)
                report['later_range'] = {**proof, 'offset': offset}
                if valid_range(proof, later_span, offset, span[2]):
                    report.update(seek='passed_nonzero_range', stage='complete', stream_size_bytes=span[2])
    except HTTPError as error:
        report['http_error'] = error.code
        error.close()
    except (ValueError, OSError) as error:
        report['error_type'] = type(error).__name__
    return report


def member(value):
    return SimpleNamespace(get=lambda: value)


def live_sample(settings, options):
    cfg = SimpleNamespace(tvb_core=member(True), jvm=member(False), cloud_reuse=member(False),
                          cache_enabled=member(True))
    args = AnalyzerWindow.arguments(cfg, settings['advanced'])
    args.timeout = options.timeout
    args.categories, args.category, args.detail_id, args.keyword = 2, [], '', ''
    args.jar = args.class_name = args.source_ext = ''
    args.allow_cloud_transfers = False
    args.preview_native_home = False
    args.jvm_trace = False
    result = {'mode': 'native', 'address': 'not_executed', 'first_read': 'not_executed', 'seek': 'not_executed',
              'potplayer': 'not_executed', 'channel': options.channel, 'line': options.line, 'media': {}}
    candidates = {}
    report = {'阶段': [], '频道': {}, '说明': []}
    channels, _, _ = analyzer.discover(settings.get('loaded_source') or settings['source'], options.timeout,
                                        8, 80, cache_dir=args.cache_dir)
    selected = [channel for channel in channels if channel.key == options.channel and channel.kind == 'JAR/DEX']
    if len(selected) != 1:
        return {**result, 'error': 'channel_not_unique'}
    channel = selected[0]

    def collect(event, data):
        if event == 'phase' and data == analyzer.METHODS['detailContent']:
            raise CatalogReady
        if event == 'content':
            for item in analyzer.object_list(data[1][0], 'list'):
                if item_can_play(item) and not item_is_folder(item) and item.get('vod_id'):
                    candidates.setdefault(analyzer.digest(str(item['vod_id'])), item)

    def choose(episodes):
        match = [row for row in episodes if row.line == options.line and not CLOUD_LINE.search(row.line)]
        if not match:
            raise ValueError('line_not_found')
        for episode in match:
            fingerprint = analyzer.digest(episode.id)
            if not options.episode_sha or fingerprint == options.episode_sha:
                result['episode_sha'] = fingerprint
                return episode
        result['error'] = 'episode_not_in_line'
        raise ValueError('episode_not_in_line')

    def progress(event, data):
        if event == 'phase':
            result['phase'] = data

    try:
        with tempfile.TemporaryDirectory(prefix='tvbox-regression-catalog-') as work:
            try:
                analyzer.analyze(channel, args, Path(work), report, collect, analyzer.check_nothing)
            except CatalogReady:
                pass
        result['jar_sha256'] = report.get('载体', {}).get('SHA256')
        result['dll_sha256'] = report.get('DLL SHA256')
        if options.jar_sha and options.jar_sha != result['jar_sha256']:
            return {**result, 'error': 'jar_changed'}
        fingerprint = options.item_sha
        if fingerprint not in candidates:
            return {**result, 'error': 'sample_not_in_catalog'}
        result['item_sha'] = fingerprint
        relay = PlaybackRelay([])
        try:
            with tempfile.TemporaryDirectory(prefix='tvbox-regression-media-') as work:
                opened = analyzer.analyze(channel, args, Path(work), {'阶段': [], '频道': {}, '说明': []},
                                           progress, analyzer.check_nothing, playback=(candidates[fingerprint], choose),
                                           relay=relay)
                if not opened:
                    return {**result, 'address': 'failed'}
                url, headers = opened
                result['address'] = 'passed'
                result['media'] = media_check(relay.register(url, headers), options.timeout)
                result.update(first_read=result['media']['first_read'], seek=result['media']['seek'])
        finally:
            relay.close()
    except (ValueError, OSError, RuntimeError) as error:
        result['error_type'] = type(error).__name__  # Never persist signed media links or credentials.
    return result


def quark_preflight(settings):
    result = {'provider': 'quark', 'mode': 'read_only', 'authenticated_read': 'not_executed',
              'transfer': 'not_executed', 'potplayer': 'not_executed'}
    directory = settings['advanced'].get('cloud_cache_dir')
    try:
        transfer = QuarkTransfer(Path(directory) if directory else analyzer.DEFAULT_CLOUD_CACHE_DIR,
                                 lambda *_: None, analyzer.check_nothing)
        result['cache_present'] = bool(transfer.rows)
        if result['cache_present']:
            payload = transfer.request('file/sort', '验证缓存登录', query={'pdir_fid': '0', '_page': 1, '_size': 1})
            result['authenticated_read'] = 'passed' if isinstance(payload.get('list'), list) else 'invalid_response'
    except (OSError, ValueError) as error:
        result['authenticated_read'] = 'failed'
        result['error_type'] = type(error).__name__
    return result


def sustained_original(local, total, mib, timeout_seconds=90):
    offset = total // 2
    length = min(mib * MIB, total - offset)
    deadline = time.monotonic() + timeout_seconds

    def check_deadline():
        if time.monotonic() >= deadline:
            raise TimeoutError

    try:
        sample, _ = measure_range(build_opener(ProxyHandler({}), NoRedirect()), local, offset, length, total,
                                  check_deadline, delivery_stats=True)
    except TimeoutError:
        sample = {'outcome': 'time_budget_exhausted'}
    return {'offset': offset, 'requested_bytes': length, 'total_bytes': total, **sample}


def quark_managed_read(settings, *, original=False, sustained_mib=None):
    mode = 'quark-managed-original' if original else 'quark-managed-read'
    result = dict(provider='quark', mode=mode, stage='restore_cached_login',
                  authenticated_read='not_executed', address='not_executed', first_read='not_executed',
                  seek='not_executed', transfer='not_executed', potplayer='not_executed')
    if sustained_mib is not None:
        result['sustained'] = {'outcome': 'not_executed'}
    directory = settings['advanced'].get('cloud_cache_dir')
    try:
        client = QuarkTransfer(Path(directory) if directory else analyzer.DEFAULT_CLOUD_CACHE_DIR,
                               lambda *_: None, analyzer.check_nothing)
        result['cache_present'] = bool(client.rows)
        if not client.rows:
            return result
        result['stage'] = 'verify_registered_directory'
        folder = client.workspace(create=False)
        result['authenticated_read'] = 'passed'
        result['stage'] = 'list_managed_files'
        files = client.children(folder)
        result['directory_entries'] = len(files)
        media = [row for row in files if row.get('pdir_fid') == folder and row.get('dir') is False
                 and isinstance(row.get('file_name'), str) and row['file_name'].lower().endswith(MEDIA)]
        if len(media) != 1:
            result['error'] = 'managed_media_not_unique'
            return result
        row = media[0]
        row_size = result['managed_size_bytes'] = positive_media_size(row.get('size'))
        result['stage'] = 'resolve_original' if original else 'resolve_preview'
        source = client.original(row) if original else client.preview(row['fid'])
        result['address'] = 'passed'
        result['stage'] = 'read_media'
        relay = PlaybackRelay(client.rows)
        try:
            if original:
                local = quark_original_handoff(relay, source, analyzer.check_nothing)
                result['delivery'] = 'authenticated_relay'
            else:
                local = relay.register(*source)
            proof = media_check(local, 25)
            if original and proof.get('stream_size_bytes') != row_size:
                proof['seek'] = 'original_size_mismatch'
            result.update(media=proof, first_read=proof['first_read'], seek=proof['seek'])
            if sustained_mib is not None and result['seek'] == 'passed_nonzero_range':
                result['stage'] = 'sustained_read'
                result['sustained'] = sustained_original(local, row_size, sustained_mib)
            if exit_code(result) == 0:
                result['stage'] = 'complete'
        finally:
            relay.close()
    except (ValueError, OSError, RuntimeError) as error:
        result['error_type'] = type(error).__name__
    return result


def exit_code(result):
    if result.get('mode') in ('native', 'quark-managed-read', 'quark-managed-original'):
        passed = (result.get('address') == result.get('first_read') == 'passed'
                  and result.get('seek') in ('passed_nonzero_range', 'passed_later_hls_segment'))
    else:
        passed = result.get('authenticated_read') == 'passed'
    if 'sustained' in result:
        passed = passed and result['sustained'].get('outcome') == 'ok'
    return int(not passed)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('native', 'quark-preflight', 'quark-managed-read', 'quark-managed-original'))
    parser.add_argument('--channel')
    parser.add_argument('--line')
    parser.add_argument('--item-sha')
    parser.add_argument('--episode-sha', help='Require a specific episode fingerprint on the selected line')
    parser.add_argument('--jar-sha')
    parser.add_argument('--timeout', type=analyzer.positive, default=25)
    parser.add_argument('--sustained-mib', type=int, choices=range(1, MAX_SUSTAINED_MIB + 1), metavar='1-256',
                        help='Read one bounded middle range through the authenticated Quark relay')
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    if args.mode == 'native' and not (args.channel and args.line and args.item_sha and args.jar_sha):
        parser.error('native requires --channel, --line, --item-sha and --jar-sha')
    if args.sustained_mib is not None and args.mode != 'quark-managed-original':
        parser.error('--sustained-mib requires quark-managed-original')
    settings = absolutize_settings(read_settings())
    readers = {'quark-preflight': quark_preflight, 'quark-managed-read': quark_managed_read,
               'quark-managed-original': lambda settings: quark_managed_read(settings, original=True, sustained_mib=args.sustained_mib)}
    result = live_sample(settings, args) if args.mode == 'native' else readers[args.mode](settings)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(result, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    print(json.dumps(result, ensure_ascii=False))
    return exit_code(result)


if __name__ == '__main__':
    raise SystemExit(main())
