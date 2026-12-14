"""Sample the saved subscription without PotPlayer, file transfers or private JAR approvals."""

import argparse
import json
import re
import secrets
import tempfile
import time
from copy import copy
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from types import SimpleNamespace

import analyze_source as analyzer
from analyze_source_gui import AnalyzerWindow
from source_analyzer_settings import absolutize_settings, read_settings, worker_count
from source_baidu_throughput import MAX_MIB, MAX_SUSTAINED_MIB, baidu_sustained, baidu_throughput
from source_cancellation import AnalysisCancelled, cancellation_scope
from source_cloud_login import PROVIDERS, cloud_provider
from source_cloud_transfer import (QuarkOriginalSource, QuarkTransfer, TransferError,
                                   quark_original_handoff, valid_id)
from source_media_probe import probe_dash_tracks, probe_media
from source_playback import CatalogChoice, MagnetPlaybackError, PlaybackRelay, item_is_folder
from source_uc_throughput import uc_throughput


CONFIG_LISTS = {'频道配置', '登录配置', '登陆配置', '网盘配置', '账号配置', '授权配置'}


class CatalogCollected(Exception):
    pass


class AuthorizationDialogRequired(Exception):
    pass


class ProviderLineMissing(Exception):
    pass


class CloudLinesCollected(Exception):
    pass


class IsolatedQuarkTransfer(QuarkTransfer):
    """One server-created QA folder, never the production transfer workspace."""

    def __init__(self, *args):
        super().__init__(*args)
        self.name = 'TVbox-Core-QA-' + secrets.token_hex(8)
        self.folder = None
        self.copy_id = None

    def folder_matches(self):
        return [row for row in self.list_files('file/sort', '核对临时测试目录', pdir_fid='0')
                if row.get('file_name') == self.name or row['fid'] == self.folder]

    def folder_is_owned(self):
        matches = self.folder_matches()
        return (len(matches) == 1 and matches[0]['fid'] == self.folder and matches[0].get('file_name') == self.name
                and matches[0].get('pdir_fid') == '0' and matches[0].get('dir') is True)

    def workspace(self):
        made = self.request('file', '创建临时测试目录', data={
            'pdir_fid': '0', 'file_name': self.name, 'dir_path': '', 'dir_init_lock': False})
        folder = made.get('fid')
        if not valid_id(folder) or folder == '0' or made.get('exist') is True:
            raise TransferError('夸克没有确认新建临时测试目录。')
        self.folder = folder
        self.progress('audit_workspace', self.name)
        for attempt in range(8):
            self.check_cancel()
            if self.folder_is_owned():
                return folder
            if attempt < 7:
                time.sleep(.4)
        raise TransferError('夸克临时测试目录归属校验失败。')

    def clean(self, folder):
        if folder != self.folder or self.children(folder):
            raise TransferError('夸克临时测试目录不是空目录；未清理。')

    def original(self, row):
        self.copy_id = row['fid']
        return super().original(row)

    def close(self):
        if not self.folder:
            return
        # Cleanup only the freshly created folder and the exact copy already confirmed by transfer().
        status = 'retained_unverified'
        try:
            if self.folder_is_owned() and all(row.get('pdir_fid') == self.folder and row.get('dir') is False
                                              and row['fid'] == self.copy_id for row in self.children(self.folder)):
                task = self.request('file/delete', '回收临时测试目录', data={
                    'action_type': 2, 'filelist': [self.folder], 'exclude_fids': []})
                self.wait_task(task.get('task_id'), '回收临时测试目录')
                status = 'retained'
                for attempt in range(8):
                    self.check_cancel()
                    if not self.folder_matches():
                        status = 'recycled'
                        break
                    if attempt < 7:
                        time.sleep(.4)
        except (ValueError, OSError, AnalysisCancelled):
            status = 'cleanup_unconfirmed'
        self.progress('audit_cleanup', status)


def report_template():
    return {'阶段': [], '频道': {}, '说明': []}


def choose_audit_episode(episodes, line_index, episode_index, row, *, provider=None):
    if isinstance(episodes[0], CatalogChoice):
        return episodes[0]
    lines = {}
    for episode in episodes:
        lines.setdefault(episode.line, []).append(episode)
    if provider:
        lines = {line: choices for line, choices in lines.items() if cloud_provider(line) == provider}
        if not lines:
            raise ProviderLineMissing
    if provider and line_index >= len(lines):
        raise ProviderLineMissing
    line = list(lines)[min(line_index, len(lines) - 1)]
    row['line'] = analyzer.scrub(line)
    row['line_count'] = len(lines)
    choices = lines[line]
    if episode_index is None:
        return choices[0]
    row.update(episode_index=episode_index, episode_count=len(choices))
    if not 0 <= episode_index < len(choices):
        raise ValueError('审计指定的视频序号不在所选线路中。')
    return choices[episode_index]


def qr_destination(spec):
    # Keep only a recognized provider domain. Never persist the login ticket or image.
    import base64
    from urllib.parse import urlsplit
    width, height, rgb = (spec.get(k) for k in ('width', 'height', 'rgb'))
    if (type(width) is not int or type(height) is not int or not isinstance(rgb, str)
            or not 1 <= width <= 1024 or not 1 <= height <= 1024 or len(rgb) != 4 * ((width * height * 3 + 2) // 3)):
        return 'invalid_image'
    try:
        import cv2
        import numpy as np
    except ImportError:
        return 'decoder_unavailable'
    try:
        pixels = np.frombuffer(base64.b64decode(rgb, validate=True), dtype=np.uint8).reshape(height, width, 3)
        gray = cv2.cvtColor(pixels, cv2.COLOR_RGB2GRAY)
        value, _, _ = cv2.QRCodeDetector().detectAndDecode(cv2.copyMakeBorder(gray, 16, 16, 16, 16, cv2.BORDER_CONSTANT, value=255))
        if not value:
            return 'undecoded'
        host = (urlsplit(value).hostname or '').lower().rstrip('.')
        for domain in ('quark.cn', 'uc.cn', 'baidu.com', 'ucweb.com'):
            if host == domain or host.endswith('.' + domain):
                return domain
        return 'other_host' if host else 'non_url'
    except (ValueError, cv2.error):
        return 'invalid_image'


def pin_scope(channel, source):
    return analyzer.digest([source, channel.base, channel.branch_id, channel.key, channel.site, channel.default_jar])


def make_pin(scope, item, episode, index):
    # Only plain catalog IDs; never serialize a URL, a request header, or a playback ID.
    raw = item.get('vod_id')
    if type(raw) not in (str, int) or not re.fullmatch(r'[0-9]{1,18}', str(raw)) or item_is_folder(item):
        return None
    return {'version': 1, 'scope': scope, 'item_id': str(raw), 'line_hash': analyzer.digest(episode.line),
            'episode_index': index, 'episode_name_hash': analyzer.digest(episode.name)}


def read_pin(path, scope):
    if path.stat().st_size > 1024:
        raise ValueError('Sample pin too large')
    pin = json.loads(path.read_text(encoding='utf-8'))
    if (not isinstance(pin, dict) or set(pin) != {'version','scope','item_id','line_hash','episode_index','episode_name_hash'}
            or type(pin['version']) is not int or pin['version'] != 1 or pin['scope'] != scope
            or not isinstance(pin['item_id'], str) or not re.fullmatch(r'[0-9]{1,18}', pin['item_id'])
            or type(pin['episode_index']) is not int or not 0 <= pin['episode_index'] < 100000
            or not all(isinstance(pin[k], str) and re.fullmatch(r'[a-f0-9]{16}', pin[k]) for k in ('line_hash','episode_name_hash'))):
        raise ValueError('Sample pin invalid or channel configuration changed')
    return pin


def match_pin(pin, episodes, row):
    choices = [e for e in episodes if not isinstance(e, CatalogChoice) and analyzer.digest(e.line) == pin['line_hash']]
    i = pin['episode_index']
    if i >= len(choices) or analyzer.digest(choices[i].name) != pin['episode_name_hash']:
        raise ValueError('Pinned line or episode has changed')
    row.update(line=analyzer.scrub(choices[i].line), episode_index=i, episode_count=len(choices))
    return choices[i]


class ExactSelectionMissing(ValueError):
    """The other runtime did not expose the requested playback selection."""


def selection_fingerprint(episode):
    return {key: analyzer.digest(value) for key, value in
            (('line', episode.line), ('episode', episode.name), ('play_id', episode.id))}


def match_exact_selection(expected, episodes, row):
    matching_labels = 0
    for episode in episodes:
        if isinstance(episode, CatalogChoice):
            continue
        fingerprint = selection_fingerprint(episode)
        if fingerprint == expected:
            row['line'] = analyzer.scrub(episode.line)
            row.setdefault('selected', []).append(fingerprint)
            return episode
        if all(fingerprint[key] == expected.get(key) for key in ('line', 'episode')):
            matching_labels += 1
    row['same_line_and_episode_count'] = matching_labels
    raise ExactSelectionMissing


def sample(channel, args, item, origin, check_cancel):
    row = {'item': analyzer.digest(str(item.get('vod_id') or item.get('vod_url'))), 'from': origin}
    report = report_template()

    playback_started = time.monotonic()
    def checkpoint(name):
        if getattr(args, 'audit_search_results', False):
            row.setdefault('playback_timeline_ms', []).append(
                (name, round((time.monotonic() - playback_started) * 1000)))

    def choose(episodes):
        checkpoint('选集就绪')
        if getattr(args, 'cloud_inventory', False) and not isinstance(episodes[0], CatalogChoice):
            providers = {}
            for episode in episodes:
                if key := cloud_provider(episode.line):
                    providers[key] = providers.get(key, 0) + 1
            row['provider_episodes'] = providers
            raise CloudLinesCollected
        if exact := getattr(args, 'audit_exact_selection', None):
            return match_exact_selection(exact, episodes, row)
        if pin := getattr(args, 'replay_pin', None):
            return match_pin(pin, episodes, row)
        chosen = choose_audit_episode(episodes, args.audit_line_index, getattr(args, 'audit_episode_index', None),
                                    row, provider=getattr(args, 'cloud_provider', None))
        if getattr(args, 'save_pins', None) and not isinstance(chosen, CatalogChoice):
            pin = make_pin(pin_scope(channel, args.pin_source), item, chosen, args.audit_episode_index or 0)
            if pin:
                filename = f"{row['item']}-{analyzer.digest(pin)}.json"
                analyzer.atomic_cache_write(args.save_pins / filename, json.dumps(pin).encode())
                row['pin_file'] = filename
        return chosen

    def capture(event, info):
        if event in ('audit_workspace', 'audit_cleanup'):
            row[event] = info
        if event == 'phase':
            checkpoint(info)
            row['phase'] = info
            if info in ('读取已转存的媒体文件', '读取光鸭已转存的媒体文件'):
                row['managed_copy_created'] = True

    def dialog(spec):
        row['channel_dialog'] = 'choice' if spec.get('androidChoice') is True else 'qr'
        if row['channel_dialog'] == 'choice' and isinstance(spec.get('items'), list):
            choices = [cloud_provider(label) if isinstance(label, str) else None for label in spec['items']]
            row['provider_choices'] = choices
            provider = getattr(args, 'audit_dialog_provider', None)
            if provider and choices.count(provider) == 1 and 'selected_provider' not in row:
                cache = analyzer.CloudCache(args.cloud_cache_dir)
                row['selected_cache_readable'] = bool(cache.load_session(provider))
                if row['selected_cache_readable']:
                    row['selected_provider'] = provider
                    return {'button': 'select', 'values': {'index': choices.index(provider)}}
        if row['channel_dialog'] == 'qr' and getattr(args, 'audit_dialog_provider', None):
            row['qr_destination'] = qr_destination(spec)
        raise AuthorizationDialogRequired

    relay = PlaybackRelay(analyzer.load_cloud_cookies(args, report) if args.native_only else [])
    try:
        folder = Path(relay.resources.enter_context(tempfile.TemporaryDirectory(prefix='tvbox-audit-media-')))
        resolved = analyzer.analyze(channel, args, folder, report, capture, check_cancel,
                                    playback=(item, choose), relay=relay, dialog_handler=dialog)
        if resolved is None:
            row['outcome'] = 'no_media_address'
        else:
            checkpoint('取得媒体地址')
            row['phase'] = 'request_media'
            if isinstance(resolved, QuarkOriginalSource):
                quark_original_handoff(relay, resolved, check_cancel)
                row['outcome'] = 'original_ranges_verified'
                row['media'] = {'source_size_bytes': resolved.size, 'ranges_verified': 2, 'delivery': 'authenticated_relay'}
            elif mib := getattr(args, 'uc_throughput_mib', None):
                row['uc_throughput'] = uc_throughput(relay, resolved, mib, check_cancel)
                row['outcome'] = row['uc_throughput']['outcome']
            elif mib := getattr(args, 'sustained_mib', None):
                row['sustained'] = baidu_sustained(resolved, mib, check_cancel)
                row['outcome'] = row['sustained']['outcome']
            elif mib := getattr(args, 'throughput_mib', None):
                row['throughput'] = baidu_throughput(relay, resolved, mib, check_cancel)
                row['outcome'] = row['throughput']['outcome']
            else:
                if getattr(args, 'cloud_provider', None):
                    row['outcome'], row['media'] = probe_media(relay, *resolved, check_cancel, seek=True)
                else:
                    row['outcome'], row['media'] = probe_media(relay, *resolved, check_cancel)
    except CloudLinesCollected:
        row['outcome'] = 'provider_lines' if row['provider_episodes'] else 'no_recognized_provider_line'
    except ExactSelectionMissing:
        row['outcome'] = 'fixed_selection_unavailable'
    except ProviderLineMissing:
        row['outcome'] = 'provider_line_missing'
    except AuthorizationDialogRequired:
        row['outcome'] = 'channel_dialog_required'
    except MagnetPlaybackError:
        row['outcome'] = 'magnet_requires_resolution'
    except AnalysisCancelled:
        row['outcome'] = 'timeout'
    except Exception as error:
        row['outcome'] = 'playback_failed'
        row['error'] = type(error).__name__ if relay.cloud_cookies else analyzer.scrub(error)
    finally:
        relay.close()
    if getattr(args, 'audit_dialog_provider', None):
        row['dll_received_cookies'] = report.get('网盘 Cookie 缓存', {}).get('DLL 已接收')
        row['channel_config'] = report.get('频道网盘配置')
    return row


def date_only_title(item):
    title = str(item.get('vod_name', '')).strip()
    return bool(re.fullmatch(r'[0-9]{4}([-/.])[0-9]{1,2}\1[0-9]{1,2}', title))


def ranked_samples(candidates):
    # Within each title group, cover distinct lists before taking another from the same list.
    ranked = []
    for date_only in (False, True):
        seen = set()
        remaining = []
        for item, origin in candidates:
            if date_only_title(item) == date_only:
                (remaining if origin in seen else ranked).append((item, origin))
                seen.add(origin)
        ranked.extend(remaining)
    return ranked


def audit(index, channel, args, sample_count, budget):
    row = {'index': index, 'channel': analyzer.scrub(channel.name), 'key': analyzer.scrub(channel.key),
           'kind': channel.kind, 'catalog': {}, 'samples': []}
    if '配置' in channel.name:
        row.update(disposition='cloud_login_config', candidate_count=0, seconds=0)
        return row

    catalog = report_template()
    items, folders = {}, {}
    deadline = time.monotonic() + budget

    def check_cancel():
        if time.monotonic() >= deadline:
            raise AnalysisCancelled('channel budget exhausted')

    if pin := getattr(args, 'replay_pin', None):
        with cancellation_scope(check_cancel):
            row['samples'].append(sample(channel, args, {'vod_id': pin['item_id']}, '固定样本详情', check_cancel))
        row['seconds'] = round(budget + time.monotonic() - deadline, 1)
        return row

    catalog_phase = None

    def collect(event, info):
        nonlocal catalog_phase
        if event == 'phase':
            if info == analyzer.METHODS['detailContent']:
                raise CatalogCollected
            catalog_phase = info
            return
        if event != 'content':
            return
        label, sides = info
        if getattr(args, 'audit_search_results', False) and label != '搜索结果':
            return
        if label.rsplit(' · ', 1)[-1].strip() in CONFIG_LISTS:
            row.setdefault('config_lists', []).append(label)
            return
        documents = [document for document in sides if isinstance(document, dict)]
        lists = [analyzer.object_list(document, 'list') for document in documents]
        observed = {'classes': sum(len(analyzer.object_list(d, 'class')) for d in documents),
                    'items': sum(map(len, lists))}
        if getattr(args, 'audit_catalog_ids', False):
            observed['id_sets'] = []
            for entries in lists:
                ids = {str(entry.get('vod_id') or entry.get('vod_url')) for entry in entries
                       if entry.get('vod_id') or entry.get('vod_url')}
                observed['id_sets'].append({'count': len(ids), 'fingerprint': analyzer.digest(sorted(ids))})
        row['catalog'][label] = observed
        for entries in lists:
            for item in entries:
                entry_id = item.get('vod_id') or item.get('vod_url')
                if entry_id and item.get('vod_name'):
                    pool = folders if item_is_folder(item) else items
                    key = str(entry_id)
                    if key not in pool or (date_only_title(pool[key][0]) and not date_only_title(item)):
                        pool[key] = (item, label)

    try:
        with cancellation_scope(check_cancel), tempfile.TemporaryDirectory(prefix='tvbox-audit-catalog-') as folder:
            catalog_args = copy(args)
            if getattr(args, 'audit_search_results', False):
                catalog_args.search_only = True
            started = time.monotonic()
            analyzer.analyze(channel, catalog_args, Path(folder), catalog, collect, check_cancel)
            if getattr(args, 'audit_search_results', False):
                row['search_total_ms'] = round((time.monotonic() - started) * 1000)
    except CatalogCollected:
        pass
    except AnalysisCancelled:
        row['budget_exhausted'] = True
        if catalog_phase is not None:
            row['budget_phase'] = catalog_phase
    except Exception as error:
        row['catalog_error'] = type(error).__name__ if args.reuse_cloud_cookies else analyzer.scrub(error)
    row['notes'] = catalog['说明']
    row['stages'] = [{side: {key: stage[side].get(key) for key in ('状态', '原因', '耗时 ms')}
                      for side in ('DLL', 'JVM')} | {'method': stage['方法']} for stage in catalog['阶段']]
    for observed, stage in zip(row['stages'], catalog['阶段']):
        for side in ('DLL', 'JVM'):
            diagnostics = [event for event in stage[side].get('证据', []) if event.startswith('OkHttp HTTP ')]
            if diagnostics:
                observed[side]['application_http'] = diagnostics
    candidates = list(items.values()) or list(folders.values())
    row['candidate_count'] = len(candidates)
    if args.audit_fingerprints:
        by_fingerprint = {analyzer.digest(str(item.get('vod_id') or item.get('vod_url'))): (item, origin)
                          for item, origin in candidates}
        row['missing_fingerprints'] = [fingerprint for fingerprint in args.audit_fingerprints
                                       if fingerprint not in by_fingerprint]
        selected = [by_fingerprint[fingerprint] for fingerprint in args.audit_fingerprints
                    if fingerprint in by_fingerprint]
    else:
        selected = ranked_samples(candidates)[:sample_count]
    for item, origin in selected:
        if time.monotonic() >= deadline:
            row['budget_exhausted'] = True
            break
        with cancellation_scope(check_cancel):
            row['samples'].append(sample(channel, args, item, origin, check_cancel))
    row['seconds'] = round(budget + time.monotonic() - deadline, 1)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--channel', help='match part of the name or key')
    parser.add_argument('--indices', type=lambda value: {int(i) for i in value.split(',')},
                        help='comma-separated channel indices for a targeted retest')
    pins = parser.add_mutually_exclusive_group()
    pins.add_argument('--save-pins', type=Path, help='save replayable numeric-ID samples in this local directory')
    pins.add_argument('--replay-pin', type=Path, help='reopen a saved detail directly; requires one matching channel')
    parser.add_argument('--search-results', action='store_true', help='sample only results from a keyword search')
    parser.add_argument('--keyword', help='override the saved keyword')
    parser.add_argument('--scripts', action='store_true', help='audit only scripts with the JVM reference runtime')
    parser.add_argument('--reuse-login-cache', action='store_true',
                        help='allow scoped native Cookie reuse; still no file transfers or private JAR approvals')
    parser.add_argument('--samples', type=int, default=3, choices=range(1, 6))
    parser.add_argument('--fingerprint', action='append', default=[],
                        help='retest a specific item fingerprint from a previous audit (repeatable)')
    parser.add_argument('--dialog-provider', choices=tuple(PROVIDERS),
                        help='select this cached provider once when the channel asks')
    parser.add_argument('--line-index', type=int, default=0, choices=range(0, 10))
    parser.add_argument('--episode-index', type=int, help='zero-based episode or file index on the selected line')
    network_test = parser.add_mutually_exclusive_group()
    network_test.add_argument('--throughput-mib', type=int, choices=range(1, MAX_MIB + 1), metavar='1-32',
                              help='compare direct vs relay on two bounded ranges of a specific Baidu sample')
    network_test.add_argument('--sustained-mib', type=int, choices=range(1, MAX_SUSTAINED_MIB + 1), metavar='1-256',
                              help='measure one longer direct read from the midpoint of a specific Baidu sample')
    network_test.add_argument('--cloud-inventory', action='store_true',
                              help='inventory recognized provider labels without resolving a media URL')
    network_test.add_argument('--uc-throughput-mib', type=int, choices=range(1, MAX_SUSTAINED_MIB + 1),
                              metavar='1-256', help='audit bare UC access and measure one authenticated relay read')
    parser.add_argument('--cloud-provider', choices=tuple(PROVIDERS), help='select only matching playback lines')
    parser.add_argument('--allow-managed-transfer', action='store_true',
                        help='allow the existing managed TVbox-Core transfer for one pinned Quark/Guangya sample')
    parser.add_argument('--isolated-quark-transfer', action='store_true',
                        help='run the pinned Quark transfer in a fresh test folder, not TVbox-Core')
    parser.add_argument('--timeout', type=int, default=15)
    parser.add_argument('--budget', type=int, default=90)
    parser.add_argument('--catalog-ids', action='store_true', help='record hashed catalog ID sets per result')
    options = parser.parse_args()
    if options.episode_index is not None and options.episode_index < 0:
        parser.error('--episode-index must be non-negative')
    if options.dialog_provider and not (options.reuse_login_cache and options.channel and len(options.fingerprint) == 1):
        parser.error('--dialog-provider requires --reuse-login-cache, --channel and one --fingerprint')
    if options.allow_managed_transfer and (not options.reuse_login_cache or options.scripts or options.cloud_inventory
            or options.cloud_provider not in ('quark', 'guangya') or len(options.fingerprint) != 1
            or not (options.channel or options.indices)):
        parser.error('--allow-managed-transfer requires Quark or Guangya, login cache, one channel and one fingerprint')
    if options.isolated_quark_transfer and (not options.allow_managed_transfer or options.cloud_provider != 'quark'):
        parser.error('--isolated-quark-transfer requires a pinned --allow-managed-transfer Quark sample')
    mode = ('--uc-throughput-mib' if options.uc_throughput_mib else
            '--sustained-mib' if options.sustained_mib else
            '--throughput-mib' if options.throughput_mib else None)
    if mode and (options.scripts or not options.reuse_login_cache
            or len(options.fingerprint) != 1 or not (options.channel or options.indices)):
        parser.error(f'{mode} requires --reuse-login-cache, --channel or --indices, and one --fingerprint')
    settings = absolutize_settings(read_settings())
    state = SimpleNamespace(tvb_core=SimpleNamespace(get=lambda: not options.scripts and settings.get('tvb_core', True)),
                            jvm=SimpleNamespace(get=lambda: options.scripts or settings.get('jvm', False)),
                            cloud_reuse=SimpleNamespace(get=lambda: options.reuse_login_cache),
                            cache_enabled=SimpleNamespace(get=lambda: settings.get('cache_enabled', True)))
    fields = dict(settings.get('advanced', {}))
    args = AnalyzerWindow.arguments(state, fields)
    source = settings.get('loaded_source') or settings.get('source')
    if not source:
        parser.error('no source in saved analyzer settings')
    args.audit_search_results = options.search_results
    args.audit_catalog_ids = options.catalog_ids
    args.timeout = max(1, options.timeout)
    args.keyword = options.keyword or settings.get('keyword', '').strip() or '地球'
    args.categories, args.category, args.detail_id = 3, [], ''
    args.allow_cloud_transfers = options.allow_managed_transfer
    if options.isolated_quark_transfer:
        args.native_only, args.jvm_only = True, False
        args.quark_audit_transfer_factory = IsolatedQuarkTransfer
        args.host_transfer_only = True
    args.managed_transfer_provider = options.cloud_provider if options.allow_managed_transfer else None
    args.cloud_provider = options.cloud_provider
    args.cloud_inventory = options.cloud_inventory
    args.audit_dialog_provider = options.dialog_provider
    args.audit_line_index = options.line_index
    args.audit_episode_index = options.episode_index
    args.throughput_mib = options.throughput_mib
    args.sustained_mib = options.sustained_mib
    args.uc_throughput_mib = options.uc_throughput_mib
    args.audit_fingerprints = tuple(dict.fromkeys(options.fingerprint))
    args.preview_native_home = args.jvm_trace = False
    channels, issues, _ = analyzer.discover(source, args.timeout, 8, 80, cache_dir=args.cache_dir)
    if len(channels) > 1:
        for key in ('jar', 'class_name', 'source_ext', 'jvm_jar', 'jvm_companion'):
            setattr(args, key, '' if key != 'jvm_jar' else None)
    selected = [(i, c) for i, c in enumerate(channels, 1)
                if (not options.scripts or c.kind in analyzer.SCRIPT_KINDS)
                and (not options.channel or options.channel in c.name or options.channel in c.key)
                and (options.indices is None or i in options.indices)]
    if (mode or options.allow_managed_transfer) and len(selected) != 1:
        parser.error(f'{mode or "--allow-managed-transfer"} requires exactly one matching channel')
    args.save_pins, args.pin_source, args.replay_pin = options.save_pins, source, None
    if options.replay_pin:
        if (len(selected) != 1 or not (options.channel or options.indices) or options.fingerprint or mode
                or options.allow_managed_transfer or options.dialog_provider or options.cloud_provider or options.cloud_inventory):
            parser.error('--replay-pin requires one explicit channel and cannot override the pinned selection')
        try:
            args.replay_pin = read_pin(options.replay_pin, pin_scope(selected[0][1], source))
        except (ValueError, OSError) as exc:
            parser.error(str(exc))
    options.out.parent.mkdir(parents=True, exist_ok=True)
    print(json.dumps({'channels': len(channels), 'selected': len(selected), 'inventory_issues': len(issues),
                      'workers': worker_count(args.workers), 'dll_sha256': analyzer.sha256_file(args.dll)},
                     ensure_ascii=False), flush=True)
    outcomes = Counter()
    isolated_pass = False
    with options.out.open('w', encoding='utf-8') as output, ThreadPoolExecutor(args.workers) as pool:
        pending = [pool.submit(audit, i, c, args, options.samples, options.budget) for i, c in selected]
        for future in as_completed(pending):
            row = future.result()
            output.write(json.dumps(row, ensure_ascii=False) + '\n')
            output.flush()
            if options.isolated_quark_transfer:
                isolated_pass = (len(row['samples']) == 1 and
                                 row['samples'][0].get('outcome') == 'original_ranges_verified' and
                                 row['samples'][0].get('audit_cleanup') == 'recycled')
            statuses = [sample['outcome'] for sample in row['samples']]
            outcomes.update(statuses or [row.get('disposition', 'no_samples')])
            print(row['index'], row['channel'], statuses or 'no_samples', row['seconds'], flush=True)
    print(json.dumps(outcomes), flush=True)
    return int(options.isolated_quark_transfer and not isolated_pass)


if __name__ == '__main__':
    raise SystemExit(main())
