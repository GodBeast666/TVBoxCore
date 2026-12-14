"""List TVBox subscription channels and compare a selected channel on Windows."""

import argparse
import contextlib
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from itertools import islice
from pathlib import Path
from urllib.parse import urlencode, urlsplit
from zipfile import ZipFile

from inspect_jar_protection import markdown_row
from jvm_trace import build_agent, export_trace, matching_payloads, trace_compiler, xiugou_trace_java
from source_analyzer_settings import DEFAULT_CLOUD_CACHE_DIR, cache_directory, read_settings
from source_cancellation import AnalysisCancelled, run_command
from source_media_probe import probe_original, probe_preview, probe_public
from source_inventory import (TEXT_LIMIT, atomic_cache_write, checked_carrier, cms_snapshot, discover, encode_json, ext_argument,
                              fingerprint, inspect_script, prepare_jar, read_input, remote, resolve)
from source_probe_runtime import (HIDE_CONSOLE, JVM_COMPANIONS, Session,
                                  jar_entries, sha256_file, start_jvm)
from source_cloud_login import CHECK_URLS, SESSION_NAMES, CloudCache, PROVIDERS, cloud_provider, playback_cookie_header, same_share_preview
from source_aliyun_catalog import AliyunShareCatalog, aliyun_cdn_url, aliyun_share_link
from source_aliyun_original import AliyunOriginal, AliyunOriginalError, AliyunOriginalSource, aliyun_original_url, verify_original
from source_aliyun_playback import AliyunPreviewSource, aliyun_share_preview, verify_aliyun_relay
from source_cloud_transfer import QuarkOriginalSource, QuarkTransfer, quark_episode, quark_original_handoff
from source_guangya_transfer import GuangyaTransfer, guangya_episode, guangya_share_link
from source_baidu_playback import BaiduPlayback, baidu_direct_handoff, baidu_episode, baidu_share_link
from source_uc_playback import UcPlayback, uc_episode
from source_playback import (CatalogChoice, PlaybackAuthError, PlaybackRelay, bili_progressive_source, can_use_direct_episode,
                             direct_media_url, Episode, episode_list, inactive_proxy_parameters, item_can_play, item_is_folder, launch_potplayer,
                             playback_failure, playback_url, player_method_unavailable, player_source, recover_acceleration_proxy, recover_hls_proxy,
                             stream_url, validated_media_source, webpage_playback_source)
from source_reference import (Companion, HttpType4, RUNTIME, companion_api, import_cat,
                              prepare_direct_script)

ROOT = Path(__file__).resolve().parents[1]
BUNDLED_DLL = RUNTIME / 'native/TVBoxCore.dll'
UPSTREAM_EMPTY_RESPONSE = re.compile(r'Spider 返回空结果，期间收到 HTTP ([45][0-9]{2})')


def _dll_candidates():
    """按优先级给出候选 DLL：环境变量 -> 一键发布 -> 便携运行时 -> 其他构建。"""
    override = os.environ.get('TVBOX_DLL')
    if override:
        yield Path(override).expanduser()
    yield ROOT / 'build/oneclick-release/bin/TVBoxCore.dll'
    yield BUNDLED_DLL
    yield ROOT / 'build/out/bin/TVBoxCore.dll'
    build = ROOT / 'build'
    if build.is_dir():
        found = []
        for path in build.glob('**/bin/TVBoxCore.dll'):
            try:
                found.append((path.stat().st_mtime, path))
            except OSError:
                continue
        for _, path in sorted(found, key=lambda item: item[0], reverse=True):
            yield path


def find_default_dll():
    """不写死盘符：以项目根为基准查找可用的 TVBoxCore.dll。"""
    for path in _dll_candidates():
        try:
            if path.is_file():
                return path
        except OSError:
            continue
    return ROOT / 'build/oneclick-release/bin/TVBoxCore.dll'


DEFAULT_DLL = find_default_dll()
SCRIPT_KINDS = {'JS', 'Python', 'CatNode', 'PHP'}
DEFAULT_JS_INIT_TIMEOUT = 70  # Companion may need to fetch and initialize the script module graph.
NATIVE_KINDS = {'CMS', 'HTTP', 'JAR/DEX'}
METHODS = {'__warm__': '加载与初始化', 'homeContent': '首页',
           'homeVideoContent': '首页推荐', 'categoryContent': '分类',
           'searchContent': '搜索', 'detailContent': '详情', 'playerContent': '播放地址'}


_SECRET_MARKER = re.compile(r'token|cookie|authorization|password|secret|signature|api[_-]?key|response[_-]?key', re.I)
# Necessary literal markers for the evidence patterns below. This is only a
# rejection filter: every candidate still passes through full redaction.
_EVIDENCE_MARKER = re.compile(r'warm|worker|内置方法|implemented|未找到方法|HTTP|OkHttp|loopback request|Guest Runtime.exec|选用|未实现的指令|'
                              r'propagated|Superclass|Primitive|SpiderHost|java\.lang\.|^\W*at\b')


def scrub(value):
    text = re.sub(r'(?i)(?:https?://|file://)\S+', '<URL>', str(value))
    # Registration errors can contain signing material in multiple data fields.
    # Preserve the status and message regardless of the order of those fields.
    if re.search(r'"response[_-]?key"\s*:', text, re.I):
        text = re.sub(r'("data"\s*:\s*)\{[^\r\n]*', r'\1<脱敏>', text, count=1)
    if _SECRET_MARKER.search(text):
        text = re.sub(r'(?i)([\w.-]*(?:token|cookie|authorization|password|secret|signature|api[_-]?key|response[_-]?key)[\w.-]*'
                  r'["\']?\s*[:=]\s*).+', r'\1<脱敏>', text)
    text = text[:360]
    return text if text.isprintable() else ''.join(char if char.isprintable() else ' ' for char in text)


def digest(value):
    return fingerprint(encode_json(value).encode())[:16]


def object_list(document, key):
    value = document.get(key) if isinstance(document, dict) else None
    return [item for item in value if isinstance(item, dict)] if isinstance(value, list) else []


CATALOG_MATCH = '目录片名匹配'


def rate_limited(stage):
    return any(re.match(r'(?:WinHTTP status=|OkHttp HTTP )429(?: |$)', event)
               for event in stage.get('证据', []))


def can_match_catalog(document, stage):
    """Allow local matches for empty search results, keeping the original stage intact."""
    if isinstance(document, dict) and document.get('list') == []:
        return True
    if document is not None or not (stage.get('状态') == '空字符串' or
                                    (stage.get('状态') == '失败' and stage.get('原因') == 'searchContent 返回空')):
        return False
    # An inherited empty Spider implementation makes no request. Avoid issuing
    # more requests for an empty string following an upstream failure.
    return not any(event.startswith(('WinHTTP ', 'OkHttp HTTP ', 'HTTP ')) for event in stage.get('证据', []))


def catalog_matches(keyword, pages):
    term = keyword.strip().casefold()
    matches = {}
    for page in pages:
        for row in object_list(page, 'list'):
            name, identifier = row.get('vod_name'), item_id(row)
            if (term and isinstance(name, str) and term in name.casefold()
                    and identifier is not None and not item_is_folder(row)):
                matches.setdefault(identifier, row)
    return {'list': list(matches.values())}


def links(value):
    for entry in value if isinstance(value, list) else [value]:
        url = entry.get('url') if isinstance(entry, dict) else entry
        if not isinstance(url, str) or not url:
            continue
        try:
            parts = urlsplit(url)
            yield {'协议': parts.scheme or '相对路径', '路径指纹': digest(parts.path),
                   '主机指纹': digest(parts.hostname), '有查询参数': bool(parts.query)}
        except ValueError:
            yield {'地址格式': '无法解析'}


def shape(document):
    if not isinstance(document, dict):
        return {'类型': type(document).__name__}
    result = {'字段': sorted(document), '分类数': len(object_list(document, 'class')),
              '条目数': len(object_list(document, 'list'))}
    if document.get('tvbox_catalog_repair') == 'extra_closing_brace':
        result['目录修复'] = '移除完整分类对象后的单个多余右花括号'
    if (document.get('tvbox_resolver') == 'bili_progressive' and
            document.get('tvbox_original_error') == 'loopback_connect_timeout'):
        result.update({'补充解析': 'bili_progressive', '原始播放': '回环连接超时 12002'})
    if (document.get('tvbox_resolver') == 'same_file_preview' and
            document.get('tvbox_original_error') in ('UnsatisfiedLinkError', 'empty_url')):
        result.update({'补充解析': 'same_file_preview', '原始播放': document['tvbox_original_error']})
    if 'url' in document:
        result['地址'] = list(links(document['url']))
        for key in ('parse', 'jx'):
            if str(document.get(key)).lower() in ('0', '1', 'true', 'false'):
                result[key] = document[key]
    for key in ('header', 'headers'):
        if key in document:
            headers = document[key]
            if isinstance(headers, str):
                try:
                    headers = json.loads(headers)
                except ValueError:
                    pass
            if isinstance(headers, dict):
                result['请求头'] = sorted(str(name).lower() for name in headers)
    return result


def differences(left, right, limit=12):
    output = []

    def walk(a, b, path):
        if len(output) >= limit:
            return
        if type(a) is not type(b):
            output.append({'路径': path, '变化': '类型', 'DLL': type(a).__name__, 'JVM': type(b).__name__})
        elif isinstance(a, dict):
            for key in sorted(a.keys() | b.keys()):
                if len(output) >= limit:
                    break
                child = path + '/' + key.replace('~', '~0').replace('/', '~1')
                if key not in a or key not in b:
                    output.append({'路径': child, '变化': '仅 DLL 有字段' if key in a else '仅 JVM 有字段'})
                else:
                    walk(a[key], b[key], child)
        elif isinstance(a, list):
            if len(a) != len(b):
                output.append({'路径': path, '变化': '数组长度', 'DLL': len(a), 'JVM': len(b)})
            for index, (first, second) in enumerate(zip(a, b)):
                if len(output) >= limit:
                    break
                walk(first, second, path + '/' + str(index))
        elif a != b:
            output.append({'路径': path, '变化': '值', 'DLL 指纹': digest(a), 'JVM 指纹': digest(b)})

    walk(left, right, '')
    return output


# Match fields on a single completed OkHttp exchange. Never join application
# metadata to a status or response shape from another concurrent request.
_HTTP_REPLY = re.compile(
    r'\[net_crypto\] OkHttp (?:GET|POST) [^\r\n]*? status=(2\d{2}) response_bytes=(\d+) '
    r'response_sha256=[a-f0-9]{64} response_shape=(\S+) response_meta=(\S+) elapsed_ms=\d+')
_CHECK_PREFIX = 'OkHttp 校验响应 '


def rejected_catalog_status(statuses):
    """Only diagnose rejection when every observed HTTP reply failed."""
    replies = [status for status in statuses if status and status >= 200]
    return replies[-1] if replies and all(400 <= s < 600 for s in replies) else None


def read_evidence(path, offset):
    if not path.is_file():
        return offset, []
    # A stuck Spider can emit hundreds of MB before the subprocess is terminated.
    # Retain early initialization and recent failure evidence with bounded I/O.
    window = 512 * 1024
    with path.open('rb') as stream:
        end = stream.seek(0, os.SEEK_END)
        stream.seek(min(offset, end))
        if end - offset <= 2 * window:
            chunks = [stream.read(max(0, end - offset))]
        else:
            chunks = [stream.read(window).rpartition(b'\n')[0]]
            stream.seek(end - window)
            chunks.append(stream.read(window).partition(b'\n')[2])
    evidence = []
    runtime_gaps = []
    application_errors = []
    http_statuses = []
    check_counts = {'true': 0, 'false': 0}
    transport_errors = []
    loopback_requests = []
    warm_timings = []
    worker_timings = []
    worker_frames = []
    for line in (line for chunk in chunks for line in chunk.decode('utf-8', errors='replace').splitlines()):
        if not _EVIDENCE_MARKER.search(line):
            continue
        if reply := re.search(r'\[net_crypto\] OkHttp (?:GET|POST) endpoint=\S+.*? status=(\d{3}) response_bytes=', line):
            http_statuses.append(int(reply[1]))
        # This records a request, not the destination of a later timeout. Other
        # threads may issue unrelated requests within the same Spider call.
        local = re.search(r'\[http\] loopback request port=([0-9]{1,5}) path_sha256=[a-f0-9]{64} configured=([01])(?:\s|$)', line)
        if local and 0 < int(local[1]) <= 65535:
            loopback_requests.append(f'WinHTTP 回环请求 port={local[1]} configured={local[2]}')
        if runtime := re.search(r'\[java\] Guest Runtime\.exec unavailable kind=(shell|executable)(?:\s|$)', line):
            runtime_gaps.append('Android 进程启动不可用：' + runtime[1])
        if result := _HTTP_REPLY.search(line):
            status, size, shape_fields, meta = result.groups()
            fields = set(shape_fields.split(','))
            values = set(meta.split(','))
            code = re.search(r'(?:^|,)code=([45]\d{2}|-[1-9][0-9]{0,9})(?:,|$)', meta)
            if code:
                application_errors.append(f'OkHttp HTTP {status} JSON code={code[1]} bytes={size}')
            if {'challenge_id:string', 'success:bool'} <= fields:
                for value in ('true', 'false'):
                    if f'success={value}' in values:
                        check_counts[value] += 1
        line = scrub(line)
        if timing := re.search(r'Spider warm stage=(?:carrier|class|construct|init|host|host_init|host_init_origin|host_guard|class_init|constructor) ok=[01] elapsed_ms=\d+\.\d+', line):
            warm_timings.append(timing[0])
        if timing := re.search(r'Java worker drain workers=\d+ io_wait_intervals=\d+ forced_stop=[01] elapsed_ms=\d+\.\d+', line):
            worker_timings.append(timing[0])
        if timing := re.search(r'Java worker (?:locked I/O class_init=[01]|complete kind=(?:executor|L[\w/$]+;) failed=[01]) elapsed_ms=\d+\.\d+', line):
            worker_timings.append(timing[0])
        if stopped := re.search(r'Java worker stopped at L[\w/$]+;->[\w$<>]+\([^\s)]*\)[\w/$;\[]+ pc=\d+', line):
            if stopped[0] not in worker_frames and len(worker_frames) < 8:
                worker_frames.append(stopped[0])
        gap = re.search(r'(?:未实现的内置方法：|native method is not implemented: |未找到方法：)'
                        r'L[\w/$]+;->[\w$<>]+\([^\s)]*\)[\w/$;\[]+', line)
        if gap:
            runtime_gaps.append(gap[0])
        match = re.search(r'(?:WinHTTP (?:status=\d+ bytes=\d+|transport error=\d+(?: phase=(?:connect|send|headers|body) elapsed_ms=\d+\.\d+(?: status=\d+ bytes=\d+)?)?(?: resolve_ms=\d+ connect_ms=\d+ write_ms=\d+ read_ms=\d+)?)|'
                          r'选用 (?:payload/)?classes\d*\.dex 中的 L[\w/$]+;|'
                          r'(?:payload/)?classes\d*\.dex：未实现的指令：[\w/-]+ @ \w+|'
                          r'(?:payload/)?classes\d*\.dex: L[\w/$]+;->[^\s]+ propagated L[\w/$]+; at \d+|'
                          r'Superclass metadata unavailable for L[\w/$]+;|'
                          r'Primitive receiver for L[\w/$]+;->[\w$]+ \(\d+\)|'
                          r'\[SpiderHost\.ERROR\] [\w.$]+(?:: .+)?|'
                          r'java\.lang\.(?:VerifyError|LinkageError|NoClassDefFoundError|UnsatisfiedLinkError): .+|'
                          r'^\s+at [\w.$/]+\([\w.$: ]+\)|'
                          r'HTTP (?:GET|POST|PUT|DELETE|HEAD|PATCH) <URL>.*? -> \d{3})', line)
        if match:
            event = match[0].strip()
            if event.startswith('WinHTTP transport error='):
                transport_errors.append(event)
            else:
                evidence.append(event)
    runtime_gaps = list(dict.fromkeys(runtime_gaps))[:8]
    warm_timings = list(dict.fromkeys(warm_timings))[:10]
    # Keep the slowest drain events, not just whichever worker happened to finish first.
    worker_timings = sorted(set(worker_timings), key=lambda item: (-float(item.rsplit('=', 1)[1]), item))[:3]
    # Share the 16 diagnostic slots, reserving room for distinct runtime gaps.
    recent_transport = list(dict.fromkeys(reversed(transport_errors)))[:3][::-1]
    recent_local = list(dict.fromkeys(reversed(loopback_requests)))[:3][::-1]
    general = list(dict.fromkeys(recent_transport + recent_local + application_errors + evidence))[:16 - len(runtime_gaps)]
    checks = ([_CHECK_PREFIX + f"通过 {check_counts['true']} 次，拒绝 {check_counts['false']} 次"]
              if any(check_counts.values()) else [])
    rejection = rejected_catalog_status(http_statuses) if end - offset <= 2 * window else None
    if rejection:
        general.insert(0, f'OkHttp HTTP {rejection} 本次调用未观察到成功响应')
        general = general[:16 - len(runtime_gaps)]
    return end, checks + warm_timings + worker_timings + worker_frames + general + runtime_gaps


# Only emit known constants. Never forward a Spider message or a URL in private mode.
_PLAYER_TIMEOUT = re.compile(
    r'(playerContent 返回空|Spider 返回空结果，期间收到 HTTP [45][0-9]{2})（本次调用传输上下文：请求失败：12002\(ERROR_WINHTTP_TIMEOUT\) '
    r'phase=(connect|send|headers|body) url=([^\r\n]+)）')
_LOCAL_TARGET = re.compile(r'<target https?://(?:127\.0\.0\.1|localhost|\[::1\]):([0-9]{1,5})>', re.I)


_PRIVATE_JAVA_FAILURE = re.compile(
    r'未捕获 Java 异常：L(?:java/lang/(NullPointerException|ClassCastException|IllegalArgumentException|'
    r'ArrayIndexOutOfBoundsException|NumberFormatException|UnsatisfiedLinkError|IllegalStateException|'
    r'UnsupportedOperationException|RuntimeException)|java/io/(IOException)|org/json/(JSONException));(?:[:：]|$)')


class Probe:
    def __init__(self, session, log, timeout, secrets, *, private=False):
        self.session, self.log, self.timeout, self.secrets = session, log, timeout, secrets
        self.private = private
        self.offset = 0
        self.stopped = False
        self.init_checks = None

    def call(self, method, args, *, timeout=None):
        if self.stopped:
            return {'状态': '未执行', '原因': '运行时会话已结束'}, None
        started = time.perf_counter()
        timed_out = False
        timeout = self.timeout if timeout is None else timeout
        try:
            ok, raw = self.session.call(method, args, timeout)
        except (TimeoutError, OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
            ok, raw = False, str(error)
            self.stopped = True
            timed_out = isinstance(error, (TimeoutError, subprocess.TimeoutExpired))
        events = []
        if self.log is not None:
            self.offset, events = read_evidence(self.log, self.offset)
        result = {'耗时 ms': round((time.perf_counter() - started) * 1000)}
        if events:
            result['证据'] = events
        if method == '__warm__':
            self.init_checks = next((e for e in events if e.startswith(_CHECK_PREFIX)), None)
            if self.init_checks:
                result['初始化校验观测'] = self.init_checks
        if not ok:
            if (method == 'playerContent' and isinstance(raw, str) and
                    (failure := _PRIVATE_JAVA_FAILURE.match(raw)) and failure[1] == 'UnsatisfiedLinkError'):
                result['原生依赖缺失'] = True
            if method == 'playerContent' and player_method_unavailable(raw):
                result['播放方法不可用'] = True
            if timed_out:
                return {**result, '状态': '失败', '原因': f'{method} 超过 {timeout:g} 秒'}, None
            if isinstance(raw, str) and (UPSTREAM_EMPTY_RESPONSE.fullmatch(raw) or
                                         (method == 'homeContent' and raw == 'homeContent 返回空')):
                return {**result, '状态': '失败', '原因': raw}, None
            if method == 'playerContent' and isinstance(raw, str) and (match := _PLAYER_TIMEOUT.fullmatch(raw)):
                # Only the DLL's own transport diagnostic binds a timeout to a target.
                # Never echo the authority, path or query, even outside private mode.
                if not self.private and match[2] == 'connect':
                    target = _LOCAL_TARGET.fullmatch(match[3])
                    if target and 0 < int(target[1]) <= 65535:
                        result['回环连接超时端口'] = int(target[1])
                return {**result, '状态': '失败',
                        '原因': f'{match[1]}（本次调用发生 WinHTTP 超时 12002，phase={match[2]}）'}, None
            if self.private:
                # Keep only a known exception type; never copy the message, URL or custom class name.
                if isinstance(raw, str) and (match := _PRIVATE_JAVA_FAILURE.match(raw)):
                    return {**result, '状态': '失败', '原因': f'{method} 发生 {match[match.lastindex]}（已隐藏异常详情）'}, None
                # Spider exceptions may embed account details or a signed URL.
                allowed = ('Spider method not found: homeVideoContent()Ljava/lang/String;',
                           '当前宿主不支持频道要求的 Android 单选对话框，频道未返回结果',
                           'Java worker did not finish before the host call ended',
                           'playerContent 返回空',
                           '当前 DLL 不支持网盘 Cookie 复用，请在高级参数选择新版 DLL。',
                           'DLL 拒绝网盘 Cookie，或当前 DLL 未使用 WinHTTP。')
                result.update({'状态': '失败', '原因': raw if raw in allowed else f'{method} 失败（已隐藏账号会话详情）'})
                return result, None
            for value in self.secrets:
                if value:
                    raw = re.sub(r'(?<!\w)' + re.escape(value) + r'(?!\w)', '<配置>', raw)
            result.update({'状态': '失败', '原因': scrub(raw) or '运行时未返回错误详情'})
            return result, None
        if method == '__warm__':
            result['状态'] = '通过'
            return result, None
        if not raw:
            result['状态'] = '空字符串'
            return result, None
        try:
            document = json.loads(raw, parse_constant=reject_constant)
        except (ValueError, RecursionError):
            result.update({'状态': '返回非 JSON', '响应指纹': digest(raw), '字符数': len(raw)})
            return result, raw
        if method in ('homeContent', 'homeVideoContent', 'categoryContent', 'searchContent') and isinstance(document, dict):
            if not object_list(document, 'list') and not object_list(document, 'class'):
                # Use only this call's redacted diagnostics. A successful fallback can still return a list.
                for event in reversed(events):
                    rejected = re.fullmatch(r'OkHttp HTTP ([45]\d{2}) 本次调用未观察到成功响应', event)
                    if rejected:
                        result.update({'状态': '失败', '返回状态': 'JSON', '结果': shape(document),
                                       '原因': f'列表为空，本次调用收到 HTTP {rejected[1]}，未观察到成功响应。'})
                        return result, None
                    failure = re.fullmatch(r'OkHttp HTTP (2\d{2}) JSON code=([45]\d{2}) bytes=\d+', event)
                    if failure:
                        result.update({'状态': '失败', '返回状态': 'JSON', '结果': shape(document),
                                       '原因': f'目录为空，本次调用收到 HTTP {failure[1]}、业务码 {failure[2]}。'})
                        if self.init_checks:
                            result['原因'] += f' 此会话初始化日志记录了{self.init_checks}。'
                        return result, None
        result.update({'状态': 'JSON', '结果': shape(document)})
        return result, document


def retryable_home_failure(stage):
    reason = stage.get('原因', '')
    transient = re.fullmatch(r'Spider 返回空结果，期间收到 HTTP (?:502|503|504)', reason)
    return (stage.get('状态') == '失败' and bool(reason == 'homeContent 返回空' or transient)
            and not any(re.search(r'WinHTTP status=(?:4\d\d|501)\b', e) for e in stage.get('证据', [])))


def load_native_home(probe, check_cancel, progress):
    first, doc = probe.call('homeContent', [1])
    if probe.stopped or not retryable_home_failure(first):
        return first, doc
    check_cancel()
    progress('phase', '首页未取得内容，重试一次')
    final, doc = probe.call('homeContent', [1])
    return {**final, '首页首轮': first, '耗时 ms': first.get('耗时 ms', 0) + final.get('耗时 ms', 0)}, doc


def recovery_catalog(document):
    rows = [row for row in object_list(document, 'list') if row.get('vod_name') and item_id(row) is not None]
    if rows:
        types = {str(r['type_id']): r['type_name'] for r in rows if item_id(r, 'type_id') is not None and r.get('type_name')}
        return {'list': rows, 'class': [{'type_id': k, 'type_name': v} for k, v in types.items()]}


def preview_slow_home(args, folder, python, config, ext, cookies, check_cancel, done, main_ready,
                      early_catalog, publish_lock, progress, proxy_relay=None):
    if done.wait(.05):
        return

    def check_preview():
        check_cancel()
        if done.is_set():
            raise AnalysisCancelled('首页调用已结束')

    try:
        with tempfile.TemporaryDirectory(dir=folder) as temp:
            work = Path(temp)
            session = Session([python, '-S', Path(__file__).with_name('source_probe_runtime.py'), args.dll.resolve()],
                              Path(os.devnull) if cookies else work / 'stderr.log', cwd=work, check_cancel=check_preview)
            with contextlib.closing(session):
                # Match the main session's domain-scoped credentials and private logging policy.
                probe = Probe(session, None if cookies else work / 'native.log', args.timeout, [ext], private=bool(cookies))
                warm, _ = warm_native(probe, args, work, {}, config, ext, cookies, None, None, check_preview,
                                      proxy_relay=proxy_relay)
                if warm['状态'] != '通过':
                    return
                _, listing = probe.call('searchContent', ['', 0, '1'])
                catalog = recovery_catalog(listing)
                check_preview()
                if catalog:
                    while not main_ready.wait(.05):
                        check_preview()
                    with publish_lock:
                        check_preview()
                        early_catalog.append(catalog)
                        progress('content', ('备用目录', (catalog, None)))
    except (AnalysisCancelled, OSError, RuntimeError, ValueError, subprocess.SubprocessError):
        return


def reject_constant(value):
    raise ValueError(value)


def default_jvm():
    for candidate in sorted((RUNTIME / 'misatv/jvm').glob('*'), reverse=True):
        if (candidate / 'shims/spider-host.jar').is_file() and (candidate / 'jre/bin/java.exe').is_file():
            return candidate
    data = ROOT.parent / 'MisaTV-main/build'
    for subdir in ('windows/x64/runner/Release/userdata', 'channel-jvm-check-data',
                   'channel-play-check-data', 'MisaTV-TVBoxCore/userdata'):
        for candidate in sorted((data / subdir / 'jvm').glob('*'), reverse=True):
            if ((candidate / 'jre/bin/java.exe').is_file() and
                    (candidate / 'shims/spider-host.jar').is_file()):
                return candidate
    return None


def item_id(item, field='vod_id'):
    value = item.get(field)
    return str(value) if type(value) in (str, int) and str(value).strip() else None


def first_ids(documents, key, field, leaf=False):
    for document in documents:
        for item in object_list(document, key):
            value = item_id(item, field)
            if value is not None and (not leaf or not item_is_folder(item)):
                yield value


def detail_samples(pages, explicit=None):
    """Pick at most three distinct leaves, preferring shared IDs and different pages."""
    if explicit:
        return [(explicit, '手动指定', 'manual')]
    groups = []
    origins = {}
    for source, native, reference in pages:
        group = []
        for bit, doc in ((1, native), (2, reference)):
            for value in first_ids([doc], 'list', 'vod_id', leaf=True):
                if value not in origins:
                    group.append(value)
                origins[value] = origins.get(value, 0) | bit
        groups.append((source, group))
    samples = []
    for mask, origin in ((3, '两侧均返回'), (1, 'DLL'), (2, 'JVM')):
        eligible = [(source, [v for v in group if origins[v] == mask]) for source, group in groups]
        for rank in range(3):
            for source, values in eligible:
                if rank < len(values):
                    samples.append((values[rank], origin, source))
                    if len(samples) == 3:
                        return samples
    return samples


def folder_detail_samples(rows, fetch, visited=(), *, path=()):
    """Lazily sample up to three distinct leaves across at most three opaque folders."""
    seen = set(visited)
    leaves = set()
    remaining = 3

    def visit(items, depth):
        nonlocal remaining
        if path:
            folders = (item for item in items if item_is_folder(item))
            items = islice(folders, path[depth - 1] - 1, path[depth - 1])
        for item in items:
            if not remaining or len(leaves) >= 3:
                break
            folder = item_id(item)
            if not item_is_folder(item) or folder is None:
                continue
            if (folder in seen or '/' in folder or '\\' in folder
                    or re.match(r'(?i)^\s*(?:[a-z]:|file:|\.{1,2}$|~)', folder)):
                continue
            seen.add(folder)
            remaining -= 1
            doc = fetch(folder, depth)
            if path and depth < len(path):
                yield from visit(object_list(doc, 'list'), depth + 1)
                return
            for value in first_ids([doc], 'list', 'vod_id', leaf=True):
                if value in leaves:
                    continue
                leaves.add(value)
                yield value, 'DLL 子目录', 'folder'
                if len(leaves) == 3:
                    return
            if not path and depth < 2:
                yield from visit(object_list(doc, 'list'), depth + 1)

    return visit(rows, 1)


def same_input(native, reference):
    shared = set(reference)
    for value in native:
        if value in shared:
            return value, '两侧均返回'
    if native:
        return native[0], 'DLL'
    if reference:
        return reference[0], 'JVM'
    return None, None


def declared_episodes(document, requested_flag=None):
    # Only declared episodes are playerContent inputs, not UI-only media fallbacks.
    return [entry for entry in episode_list(object_list(document, 'list'), allow_media_fallback=False)
            if entry.line and (not requested_flag or entry.line == requested_flag)]


def episodes(document, requested_flag):
    for entry in declared_episodes(document, requested_flag):
        yield entry.line, entry.id


def cloud_line_samples(document, first):
    return _cloud_samples(document, first, cloud_preview_sample(document, first))


def _cloud_samples(document, first, preview):
    """Prefer the exact same episode on a paired preview, then sample other lines."""
    yield first
    provider = cloud_provider(first[0])
    if not provider:
        return
    for row in object_list(document, 'list'):
        lines = {}
        for flag, play_id in episodes({'list': [row]}, None):
            if cloud_provider(flag) == provider:
                lines.setdefault(flag, play_id)
        if lines.get(first[0]) == first[1]:
            lines.pop(first[0])
            if preview:
                lines.pop(preview[0], None)
                yield preview
            yield from list(lines.items())[:1 if preview else 2]
            return


def cloud_preview_sample(document, first):
    rows = object_list(document, 'list')
    chosen = [ep for ep in episode_list(rows, allow_media_fallback=False) if (ep.line, ep.id) == first]
    if len(chosen) == 1 and (preview := paired_preview(rows, chosen[0])):
        return preview.line, preview.id
    return None


def cloud_line_input(flag, play_id, report):
    """Describe the selected line without invoking a resolver or exposing the playback ID."""
    key = cloud_provider(flag)
    if key is None:
        return {}
    title = PROVIDERS[key][0]
    cache = report.get('网盘 Cookie 缓存', {})
    result = {'网盘': title, 'DLL 已接收该网盘缓存': bool(cache.get('DLL 已接收') and title in cache.get('已读取', []))}
    identify = {'quark': quark_episode, 'uc': uc_episode, 'baidu': baidu_episode}.get(key)
    if identify:
        result['符合网盘文件参数格式'] = identify(Episode(flag, '', play_id)) is not None
    return result


def cause(stage):
    text = ' '.join(stage[engine].get('原因', '') for engine in ('DLL', 'JVM')).lower()
    if stage['DLL'].get('原生依赖缺失'):
        return 'Android 原生依赖不可用。核对运行库与 JNI 绑定，不能仅据此判断网盘登录失效。'
    if rate_limited(stage['DLL']):
        return '本次调用期间收到 HTTP 429。请等待服务端限流解除后再验证该阶段。'
    if stage['方法'] == 'playerContent' and '线路未授权' in text:
        return '线路鉴权。频道未返回媒体地址；核对频道要求的登录与网盘缓存是否相同。'
    if '未实现的指令' in text or 'unsupported opcode' in text:
        return 'DEX 指令。查看对应 DEX 和指令位置，补一条命中该指令的回归。'
    if 'nosuchmethod' in text or 'method not found' in text or '未找到方法' in text:
        return '方法解析。核对方法签名、继承和库方法分派。'
    if 'exceptionininitializererror' in text or 'could not initialize class' in text:
        return '类初始化失败。先检查首次 <clinit> 异常及其原因，后续 NoClassDefFoundError 不代表缺少类文件。'
    if 'classnotfound' in text or '未找到 spider' in text or 'noclassdeffound' in text:
        return '类加载。核对入口类、DEX 列表与库依赖。'
    if '超时' in text or '超过' in text or 'timeout' in text:
        if 'phase=connect' in stage['DLL'].get('原因', '').lower():
            if port := stage['DLL'].get('回环连接超时端口'):
                return f'连接本机回环端口 {port} 超时。核对该频道依赖的本地服务，不能据此判定网盘登录失效。'
            ports = [match[1] for event in stage['DLL'].get('证据', [])
                     if (match := re.fullmatch(r'WinHTTP 回环请求 port=([0-9]{1,5}) configured=[01]', event))]
            if ports:
                return ('连接超时。同次调用存在本机回环请求（端口 ' + '、'.join(ports) +
                        '），请核对本地服务；仅凭同次记录不能确定超时目标或网盘登录状态。')
        return '调用超时。先核对 HTTP 状态、传输错误和双方请求条件。'
    if stage['差分'] == 'JSON 有差异':
        return 'JSON 差异。先看字段路径和值类型，再固定 HTTP 响应重跑定位。'
    return '核对该阶段的返回状态、原生错误和 JVM 异常。'


def compare_stage(method, parameters, dll, jvm, native_args, jvm_args, ext, stages, progress, *,
                  native_result=None, requested_flag=None):
    entry = {'阶段': METHODS[method], '方法': 'load_config / __warm__' if method == '__warm__' else method,
             '输入': parameters}
    documents = []
    for name, session, args in (('DLL', dll, native_args), ('JVM', jvm, [ext, *jvm_args])):
        if name == 'DLL' and native_result is not None:
            result, document = native_result
        else:
            result, document = (session.call(method, args) if session else
                                ({'状态': '未执行'}, None))
        if (method == 'categoryContent' and result['状态'] == 'JSON' and
                str(parameters.get('页')) == '1' and '分类 ID 指纹' in parameters and
                next(first_ids([document], 'list', 'vod_id'), None) is None):
            # Keep the original JSON for comparison. A home catalogue or search hit
            # does not prove that the requested category returned any items.
            evidence = next((e for e in reversed(result.get('证据', []))
                             if re.match(r'WinHTTP (?:status=[45]\d\d |transport error=)', e)), None)
            reason = '分类首页未返回有效条目 ID。'
            if evidence:
                reason += f' 本次调用记录到 {evidence}。'
            result = {**result, '状态': '失败', '返回状态': 'JSON', '原因': reason}
        if method == 'detailContent' and result['状态'] == 'JSON':
            result = {**result, '匹配剧集数': len(declared_episodes(document, requested_flag))}
        if method == 'playerContent' and result['状态'] in ('JSON', '返回非 JSON', '空字符串'):
            if reason := playback_failure(document):
                result = {**result, '返回状态': result['状态'], '状态': '失败', '原因': reason}
        entry[name] = result
        documents.append(document)
    a, b = (entry[name]['状态'] for name in ('DLL', 'JVM'))
    verdict = stage_verdict(a, b)
    if a == b and a in ('JSON', '返回非 JSON'):
        diffs = differences(*documents)
        verdict = ('JSON 有差异' if a == 'JSON' else '非 JSON 响应不同') if diffs else '一致'
        if diffs:
            entry['字段差异'] = diffs
    entry['差分'] = verdict
    stages.append(entry)
    progress('stage', entry)
    return tuple(documents)


def stage_verdict(first, second):
    if '未执行' in (first, second):
        return '单侧或未执行'
    if '失败' in (first, second):
        return '两侧失败' if first == second else '单侧失败'
    return '一致' if first == second else '返回状态不同'


def add_dex_inventory(jar, args, report):
    executable = args.dll.resolve().with_name('tvbox_dex_inventory.exe')
    if not executable.is_file():
        executable = DEFAULT_DLL.with_name(executable.name)
    carrier = report['载体']
    if not executable.is_file():
        carrier['DEX 清单状态'] = '尚未构建 tvbox_dex_inventory.exe'
        return
    try:
        completed = run_command([executable, jar.name], cwd=jar.parent, timeout=args.timeout,
                                   capture_output=True, creationflags=HIDE_CONSOLE)
        if completed.returncode:
            message = completed.stderr.decode('utf-8', errors='replace').strip()
            raise ValueError(message or f'探针退出码 {completed.returncode}')
        inventory = json.loads(completed.stdout.decode('utf-8', errors='replace'))
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        carrier['DEX 清单状态'] = '失败 · ' + scrub(error)
        return
    classes = inventory['classes']
    carrier['DEX 类定义数'] = len(classes)
    carrier['DEX 声明方法数'] = sum(len(item['methods']) for item in classes)
    carrier['DEX 类来源'] = sorted({item['dex'] for item in classes})
    if inventory['warning']:
        carrier['DEX 解析警告'] = scrub(inventory['warning'])
    carrier['DEX 清单'] = 'dex-inventory.json'
    report['_dex_inventory'] = inventory


def start_reference(channel, args, folder, report, progress, stack, ext, jar, class_hint, script_api):
    kind = channel.kind
    if args.native_only or kind == 'CMS':
        return None, {'状态': '未执行'}
    if kind == 'HTTP':
        report['参考运行时'] = 'XiugouTV type:4 HTTP 协议'
        probe = Probe(HttpType4(resolve(channel.base, channel.api), channel.site.get('header')),
                      None, args.timeout, [ext])
        return probe, probe.call('__warm__', [ext])[0]

    manual_jvm = args.jvm_runtime or args.jvm_jar or args.jvm_companion
    api = script_api or ('csp_' + args.class_name if args.class_name else companion_api(channel))
    if channel.direct_kind == 'JAR/DEX':
        api = 'csp_' + (class_hint or report['频道'].get('DLL 实际类') or 'direct')
    if kind in SCRIPT_KINDS or args.reference == 'xiugou' or (args.reference == 'auto' and not manual_jvm):
        progress('phase', '启动 XiugouTV Companion')
        try:
            options = {}
            if kind == 'JAR/DEX' and getattr(args, 'jvm_trace', False):
                target = api.removeprefix('csp_')
                if '.' not in target:
                    target = 'com.github.catvod.spider.' + target
                trace_java = xiugou_trace_java(getattr(args, 'jvm_trace_java', None))
                options = dict(java=trace_java,
                               jvm_options=build_agent(folder / 'xiugou-trace', trace_compiler(trace_java), target),
                               payloads=matching_payloads(jar, getattr(args, 'jvm_trace_payloads', None)))
            companion = Companion(folder, {'siteKey': channel.key, 'api': api,
                                           'jar': str(jar) if jar else ''},
                                  args.timeout, **options)
            stack.callback(companion.close)
            if options:
                report['_jvm_trace_log'] = companion.log
            probe = Probe(companion, companion.log, args.timeout, [ext])
            if kind == 'JS':
                init_timeout = getattr(args, 'js_init_timeout', None)
                if init_timeout is None:
                    init_timeout = max(args.timeout, DEFAULT_JS_INIT_TIMEOUT)
                progress('phase', f'初始化 JS 频道（最多 {init_timeout:g} 秒）')
                warm, _ = probe.call('__warm__', [ext], timeout=init_timeout)
                warm['时限 ms'] = round(init_timeout * 1000)
            else:
                warm, _ = probe.call('__warm__', [ext])
        except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
            warm = {'状态': '未执行', '原因': scrub(error)}
        if warm['状态'] == '通过' or kind in SCRIPT_KINDS or args.reference == 'xiugou' or not jar:
            report['参考运行时'] = 'XiugouTV Companion'
            if warm['状态'] == '通过':
                report['Companion SHA256'] = companion.digest
                return probe, warm
            return None, warm
        report['XiugouTV 初始化'] = warm
        report['说明'].append('XiugouTV 初始化未通过。' + warm.get('原因', ''))

    runtime = args.jvm_runtime or default_jvm()
    class_name = class_hint or report['频道'].get('DLL 实际类', '')
    if class_name and '.' not in class_name:
        class_name = 'com.github.catvod.spider.' + class_name
    report['参考运行时'] = 'MisaTV SpiderHost'
    if not jar or not runtime or not class_name:
        return None, {'状态': '未执行', '原因': 'MisaTV 对照需要原始 JAR、JVM 目录和可确认的入口类'}
    progress('phase', '准备 MisaTV JVM 对照')
    try:
        carrier = report['载体']
        override = args.jvm_jar or (jar if carrier['格式'] == 'class JAR' else None)
        options = (build_agent(folder / 'misatv-trace', trace_compiler(), class_name)
                   if getattr(args, 'jvm_trace', False) else ())
        session = start_jvm(runtime.resolve(), jar, override, class_name, folder, args.timeout,
                            companion_override=args.jvm_companion, jvm_options=options)
        if options:
            report['_jvm_trace_log'] = folder / 'jvm.log'
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        return None, {'状态': '未执行', '原因': scrub(error)}
    stack.callback(session.close)
    report['频道']['JVM 对照类'] = class_name
    carrier['JVM JAR SHA256'] = sha256_file(session.jar)
    carrier['JVM JAR 来源'] = ('手动指定' if args.jvm_jar else '原始 class JAR' if override else 'dex2jar')
    if session.companion:
        carrier['JVM 配套 JAR SHA256'] = sha256_file(session.companion)
        if args.jvm_companion:
            source = '手动指定'
        elif session.companion.parent == JVM_COMPANIONS:
            source = '分析器配套目录（按原始 JAR SHA256 匹配）'
        else:
            source = '同一原始 JAR 对应的本地配套包'
        carrier['JVM 配套 JAR 来源'] = source
    probe = Probe(session, folder / 'jvm.log', args.timeout, [ext])
    warm, _ = probe.call('__warm__', [ext])
    return probe if warm['状态'] == '通过' else None, warm


def analyze_snapshot(channel, args, report, progress):
    progress('phase', '读取本地 CMS 快照')
    location, data, _ = read_input(channel.api, args.timeout, TEXT_LIMIT)
    site_type = channel.site['type']
    report['载体'] = {'来源': '本地 CMS 快照', '原始文件路径': location,
                    '格式': 'CMS XML' if site_type == 0 else 'CMS JSON',
                    'SHA256': fingerprint(data), '字节数': len(data)}
    report['参考运行时'] = '本地 CMS 快照解析器'
    report['说明'].append('本地快照仅检查已有分类和条目，在线接口调用需输入 CMS 接口 URL。')
    try:
        document = cms_snapshot(data, site_type)
        result = {'状态': 'JSON', '结果': shape(document)}
        result['结果']['含播放条目数'] = sum(bool(row.get('vod_play_url')) for row in object_list(document, 'list'))
    except ValueError as error:
        result = {'状态': '失败', '原因': scrub(error)}
    stage = {'阶段': '本地快照', '方法': 'cms_snapshot', 'DLL': {'状态': '未执行'},
             'JVM': result, '差分': '单侧或未执行'}
    report['阶段'].append(stage)
    progress('stage', stage)
    if result['状态'] == 'JSON':
        progress('content', ('本地快照', (None, document)))


def load_cloud_cookies(args, report):
    if getattr(args, 'host_transfer_only', False) or not getattr(args, 'reuse_cloud_cookies', False):
        return []
    cache = CloudCache(args.cloud_cache_dir)
    cookies = []
    providers = []
    for key in SESSION_NAMES:
        label = PROVIDERS[key][0]
        try:
            if rows := cache.load(key):
                providers.append(label)
                cookies.extend(rows)
        except (ValueError, OSError):
            report['说明'].append(f'{label}缓存读取失败，可在网盘登录页重新扫码。')
    report['网盘 Cookie 缓存'] = {'已读取': providers, 'DLL 已接收': False}
    if not cookies:
        report['说明'].append('没有可复用的网盘 Cookie。')
    return cookies


def describe_channel_cloud_choices(spec, cache):
    items = spec.get('items')
    if spec.get('androidChoice') is not True or not isinstance(items, list):
        return spec
    states = {}
    labels = []
    for item in items:
        key = cloud_provider(item)
        if key is None:
            labels.append(item)
            continue
        if cache is not None and key not in states:
            try:
                states[key] = '有缓存' if cache.load_session(key) else '无可读缓存'
            except (OSError, ValueError):
                states[key] = '缓存读取失败'
        title = PROVIDERS[key][0]
        labels.append(f'{item}（{title}）' + (f' · {states[key]}' if key in states else ''))
    # Keep the JAR's option order and result index; labels are host-side only.
    return {**spec, 'items': labels}


def spider_cloud_config(ext, cookies):
    try:
        document = json.loads(ext)
    except (ValueError, RecursionError):
        return None, {}
    if not isinstance(document, dict) or not isinstance(document.get('Cloud-drive'), str):
        return None, {}
    fields = {}
    for key in ('quark', 'uc'):
        names = {*SESSION_NAMES[key], '__uid', '__kp'}
        header = playback_cookie_header([row for row in cookies if row['name'] in names], CHECK_URLS[key])
        if any(field.split('=', 1)[0] in SESSION_NAMES[key] and field.split('=', 1)[-1]
               for field in header.split('; ') if '=' in field):
            fields[key + 'Cookie'] = header
    return document, fields


def prefer_restored_quark_session(handler):
    # The JAR posts a choice dialog before polling its own restored session.
    # Return control once, then honor any subsequent interactive login request.
    offered = False

    def handle(spec):
        nonlocal offered
        items = spec.get('items')
        if (not offered and spec.get('androidChoice') is True and isinstance(items, list)
                and items and all(isinstance(item, str) and cloud_provider(item) for item in items)
                and any(cloud_provider(item) == 'quark' for item in items)):
            offered = True
            return None
        return handler(spec)

    return handle


def warm_native(probe, args, folder, report, config, ext, cookies, relay, approval, check_cancel, *, proxy_relay=None):
    init_url = None
    preference = None
    try:
        if relay and (digest := report.get('载体', {}).get('SHA256')):
            document, fields = spider_cloud_config(ext, cookies)
            # This carrier reads the encoded Quark cookie from Android preferences at startup.
            # Only expose the scoped session after the existing per-JAR approval.
            sites = config['sites']
            if (digest == 'e90ddd659d4d5e920f0900755984463780bf1a366ef0cea030e38e783d68d1fd'
                    and len(sites) == 1 and sites[0].get('api') == 'csp_MaiDuiDuiGuard' and not ext
                    and '旁载 DEX 原始文件路径' not in report['载体'] and approval and cookies):
                _, scoped = spider_cloud_config('{"Cloud-drive":""}', cookies)
                if scoped.get('quarkCookie') and approval(digest, ('quarkCookie',)):
                    preference = dict(site=sites[0]['key'], store='spUtils', key='quark_ck', value=scoped['quarkCookie'])
            if document is not None:
                original = document['Cloud-drive'].strip()
                if '旁载 DEX 原始文件路径' in report['载体']:
                    report['频道网盘配置'] = '频道使用独立载体，本次未向其提供本地登录缓存。'
                elif remote(original) or original.startswith(('//', './', '../')):
                    report['频道网盘配置'] = '保留了频道自行配置的网盘地址，未向该配置提供本地缓存。'
                elif not fields:
                    report['频道网盘配置'] = '本次未加载频道可用的夸克或 UC 登录缓存。'
                elif approval is None or not approval(digest, tuple(fields)):
                    report['频道网盘配置'] = '未授权此频道读取本地登录缓存。'
                else:
                    check_cancel()
                    init_url = relay.register_init_config(fields)
                    sites = config['sites']
                    config = {**config, 'sites': [
                        {**sites[0], 'ext': encode_json({**document, 'Cloud-drive': init_url})}, *sites[1:]]}
        check_cancel()
        cache_enabled = args.cache_dir is not None
        runtime_cache = args.cache_dir if cache_enabled else folder / 'runtime-cache'
        diagnostic_log = os.environ.get('TVBOX_DIAG_NATIVE_LOG')
        warm_args = [config, diagnostic_log or str(folder / 'native.log'), int(args.timeout * 1000), str(runtime_cache)]
        proxy_relay = proxy_relay or relay
        native_compat = getattr(args, 'native_only', False) and not getattr(args, 'raw_spider', False)
        if cookies or proxy_relay or not cache_enabled or native_compat:
            warm_args.extend(['off' if cookies else 'debug', '0' if cookies or not cache_enabled else None,
                              {'cloud_cookies': cookies, 'proxy_port': proxy_relay.port if proxy_relay else None,
                               'proxy_probe_port': proxy_relay.NATIVE_PROBE_PORT if proxy_relay else None,
                               'proxy_probe_ports': proxy_relay.NATIVE_PROBE_PORTS if proxy_relay else (),
                               **({'media_proxy_port': str(proxy_relay.port)} if native_compat and proxy_relay and
                                  (relay is not None or getattr(args, 'probe_original_media', False)) else {}),
                               **({'public_playback_fallback': '1', 'normalize_catalog_json': '1'} if native_compat else {}),
                               **({'same_file_preview': '1'} if native_compat and relay is not None and
                                  getattr(args, 'allow_quality_fallback', False) and not getattr(args, 'flag', None) else {}),
                               **({'private_preference': preference} if preference else {})}])
        warm = probe.call('__warm__', warm_args)
        if preference and warm[0]['状态'] == '通过' and probe.session.dialog_handler:
            probe.session.dialog_handler = prefer_restored_quark_session(probe.session.dialog_handler)
            report['频道网盘配置'] = '已为本次播放装入频道使用的夸克登录配置。'
        return warm
    finally:
        if init_url:
            reads = relay.revoke_init_config(init_url)
            report['频道网盘配置'] = ('频道已读取本地登录配置，但读取不等于登录成功。' if reads else
                                   '已提供本地登录配置，但频道初始化时未读取。')


def resolve_folder_item(item, probe, is_native, ext, choose, progress, check_cancel):
    visited = set()
    while item_is_folder(item):
        folder_id = item_id(item)
        if not probe or folder_id is None:
            raise ValueError('该目录没有可用的分类入口。')
        if folder_id in visited or len(visited) >= 8:
            raise ValueError('频道的播放目录包含循环或嵌套过深。')
        visited.add(folder_id)
        check_cancel()
        progress('phase', '读取播放目录')
        stage, page = probe.call('categoryContent', [folder_id, '1', 1, '{}'] if is_native else [ext, folder_id, '1', ''])
        check_cancel()
        if stage['状态'] == '失败':
            raise RuntimeError(stage['原因'])
        choices = {}
        for child in object_list(page, 'list'):
            child_id = item_id(child) or ''
            if (item_is_folder(child) and not child_id) or not item_can_play(child) or child_id in visited:
                continue
            choice = CatalogChoice('目录' if item_is_folder(child) else '条目',
                                   str(child.get('vod_name') or '播放'), child_id)
            choices.setdefault(choice, child)
        if not choices:
            raise ValueError('该播放目录没有可播放的子条目。')
        selected = choose(list(choices))
        check_cancel()
        if selected not in choices:
            raise ValueError('请选择当前目录中的条目。')
        item = choices[selected]
    return item


def resolve_baidu_share(item, choose, resolver_factory, check_cancel):
    if resolver_factory is None:
        return None
    link = next((ref for key in ('vod_id', 'vod_url') if (ref := baidu_share_link(item.get(key)))), None)
    if link is None:
        return None
    check_cancel()
    resolver = resolver_factory()
    choices = {Episode('百度分享', name, str(i)): file
               for i, (name, file) in enumerate(resolver.list_shared_videos(link))}
    if not choices:
        raise ValueError('该百度分享没有可选的视频文件。')
    chosen = choose(list(choices))
    check_cancel()
    if chosen not in choices:
        raise ValueError('请选择该分享中的视频文件。')
    return resolver.play(choices[chosen])


def resolve_aliyun_share(link, choose, cache_dir, progress, check_cancel, *, allow_original=False):
    progress('phase', '读取阿里云盘分享目录')
    videos = AliyunShareCatalog(check_cancel).catalog(link)
    modes = ('原画 · 转存到 TVbox-Core', 'HLS 转码预览') if allow_original else ('HLS 转码预览',)
    choices = {Episode('阿里云盘 ' + mode, ' / '.join(video.parts), str(index), video.size): (video, mode == modes[0] and allow_original)
               for index, video in enumerate(videos) for mode in modes}
    if not choices:
        raise ValueError('该阿里云盘分享没有可选的视频文件。')
    selected = choose(list(choices))
    check_cancel()
    if selected not in choices:
        raise ValueError('请选择该阿里云盘分享中的视频文件。')
    video, original = choices[selected]
    if original:
        return AliyunOriginal(cache_dir, progress, check_cancel).original(link, video)
    progress('phase', '恢复阿里云盘登录并解析 HLS 预览')
    return aliyun_share_preview(cache_dir, link, video, check_cancel)


def resolve_guangya_share(link, choose, adapter, check_cancel):
    check_cancel()
    choices = {Episode('光鸭云盘', name, str(index)): item
               for index, (name, item) in enumerate(adapter.list_shared_videos(link))}
    if not choices:
        raise ValueError('该光鸭分享没有可选的视频文件。')
    chosen = choose(list(choices))
    check_cancel()
    if chosen not in choices:
        raise ValueError('请选择该分享中的视频文件。')
    return adapter.transfer(choices[chosen])


PREVIEW_FOUND = '已取得同一文件的普画地址'


def resolve_dll_playback(probe, request, progress, check_cancel, vip_flags=''):
    """Host selection only. The DLL owns all Spider resolution and any retries."""
    item, choose = request
    item = resolve_folder_item(item, probe, True, '', choose, progress, check_cancel)
    candidates = episode_list([item], allow_media_fallback=False)
    if not candidates:
        identifier = item_id(item)
        if identifier is None:
            raise ValueError('该条目没有详情 ID。')
        progress('phase', '读取播放线路')
        stage, detail = probe.call('detailContent', [identifier])
        check_cancel()
        if stage['状态'] == '失败':
            raise RuntimeError(stage['原因'])
        candidates = episode_list(object_list(detail, 'list'), allow_media_fallback=False)
    if not candidates:
        raise ValueError('DLL 未返回可用的播放线路。')
    chosen = choose(candidates)
    check_cancel()
    if chosen not in candidates:
        raise ValueError('请选择当前详情中的剧集。')
    progress('phase', '解析播放地址')
    stage, document = probe.call('playerContent', [chosen.line, chosen.id, vip_flags])
    check_cancel()
    if stage['状态'] == '失败':
        raise RuntimeError(stage['原因'])
    source = player_source(document)
    if stage.get('结果', {}).get('补充解析') == 'same_file_preview':
        progress('phase', PREVIEW_FOUND)
    return source


def paired_preview(rows, chosen):
    # Do not pair by ordinal: different quality lines may reorder or omit episodes.
    matches = [entries for row in rows
               if chosen in (entries := episode_list([row], allow_media_fallback=False))]
    if len(matches) != 1:
        return None
    options = [ep for ep in matches[0] if ep.id == chosen.id and ep.name == chosen.name
               and same_share_preview(chosen.line, ep.line)]
    return options[0] if len(options) == 1 else None


def resolve_reference_playback(probe, ext, request, progress, check_cancel, *, transfers=(), vip_flags='',
                               protected_proxy_ports=(), baidu_resolver=None, aliyun_resolver=None):
    """Non-DLL reference sessions and offline snapshots only."""
    item, choose = request
    item = resolve_folder_item(item, probe, False, ext, choose, progress, check_cancel)
    rows = [item]
    candidates = episode_list(rows)
    if not candidates and probe:
        detail_id = item.get('vod_id')
        if detail_id is None or str(detail_id) == '':
            raise ValueError('该条目没有详情 ID。')
        progress('phase', '读取播放线路')
        stage, detail = probe.call('detailContent', [ext, str(detail_id)])
        check_cancel()
        if stage['状态'] == '失败':
            raise RuntimeError(stage['原因'])
        rows = object_list(detail, 'list')
        candidates = episode_list(rows)
    if not candidates:
        if result := resolve_baidu_share(item, choose, baidu_resolver, check_cancel):
            return result
        if probe and stage.get('状态') == '空字符串':
            if any('WinHTTP transport error=12002' in event for event in stage.get('证据', [])):
                raise ValueError('读取详情期间网络请求超时，频道返回了空响应。')
            raise ValueError('频道详情接口返回了空响应。')
        raise ValueError('该条目没有可用的播放线路。')
    chosen = choose(candidates)
    check_cancel()
    for identify, transfer in transfers:
        if (file := identify(chosen)) is not None:
            return transfer(file)
    if probe is None:
        return episode_source(chosen, rows)
    progress('phase', '解析播放地址')
    values = [chosen.line, chosen.id, vip_flags]
    stage, result = probe.call('playerContent', [ext, *values])
    check_cancel()
    if aliyun_resolver and stage['状态'] == 'JSON':
        url = playback_url(result)
        if aliyun_share_link(url):
            return aliyun_resolver(url)
    if stage['状态'] == 'JSON' and (recovered := recover_acceleration_proxy(result, protected_proxy_ports)):
        progress('phase', '恢复 Spider 加速代理上游地址')
        return recovered
    if params := inactive_proxy_parameters(result):
        if recovered := recover_hls_proxy(result, params):
            progress('phase', '恢复 HLS 播放地址')
            return recovered
        if recovered := bili_progressive_source(params, check_cancel):
            progress('phase', '取得带音轨的哔哩媒体地址')
            return recovered
    if direct_media_url(chosen.id) and can_use_direct_episode(stage, result):
        progress('phase', '使用条目媒体直链')
        return episode_source(chosen, rows)
    if stage['状态'] == '失败':
        reason = stage['原因']
        if re.fullmatch(r'playerContent 超过 [0-9.]+ 秒', reason):
            try:
                candidate = episode_source(chosen, rows)
            except ValueError:
                candidate = None
            if candidate and (media := validated_media_source(*candidate)):
                check_cancel()
                progress('phase', '解析超时后验证条目媒体直链')
                return media
        raise RuntimeError(reason)
    if source := webpage_playback_source(result, check_cancel):
        progress('phase', '取得网页播放媒体地址')
        return source
    return player_source(result)


def episode_source(chosen, rows):
    row = next((entry for entry in rows if chosen in episode_list([entry])), {})
    return player_source({**row, 'url': chosen.id})


def analyze(channel, args, folder, report, progress, check_cancel, *, playback=None, relay=None, approval=None,
            dialog_handler=None):
    stages = report['阶段']
    kind = channel.kind
    vip_flags = ','.join(channel.vip_flags)
    jvm_only = getattr(args, 'jvm_only', False)
    if jvm_only and args.native_only:
        raise ValueError('请至少选择一种 JAR 解析方式。')
    transfers = ()
    baidu_resolver = aliyun_resolver = None
    if playback and not args.native_only and getattr(args, 'reuse_cloud_cookies', False):
        def use_transfer(adapter):
            def transfer(file):
                factory = getattr(args, 'quark_audit_transfer_factory', None) if adapter is QuarkTransfer else None
                client = (factory or adapter)(args.cloud_cache_dir, progress, check_cancel)
                if factory is not None:
                    relay.resources.callback(client.close)
                return client.transfer(file)
            return transfer

        def play_uc(file):
            return UcPlayback(args.cloud_cache_dir, progress, check_cancel).play(file)

        def baidu_resolver():
            return BaiduPlayback(args.cloud_cache_dir, progress, check_cancel)

        def play_baidu(file):
            return baidu_resolver().play(file)

        transfers = ((uc_episode, play_uc), (baidu_episode, play_baidu))
        item, choose = playback

        def play_aliyun(link):
            allow_original = (getattr(args, 'allow_cloud_transfers', True)
                              and getattr(args, 'managed_transfer_provider', None) in (None, 'aliyun'))
            return resolve_aliyun_share(link, choose, args.cloud_cache_dir, progress, check_cancel,
                                        allow_original=allow_original)

        aliyun_resolver = play_aliyun
        transfers += ((lambda episode: episode.id if aliyun_share_link(episode.id) else None, play_aliyun),)
        if not episode_list([item]):
            links = {aliyun_share_link(item.get(field)): item[field] for field in ('vod_id', 'vod_url')
                     if aliyun_share_link(item.get(field))}
            if len(links) > 1:
                raise ValueError('条目中的阿里云盘分享地址不一致。')
            if links:
                return play_aliyun(next(iter(links.values())))
        if getattr(args, 'allow_cloud_transfers', True):
            only_provider = getattr(args, 'managed_transfer_provider', None)
            if only_provider in (None, 'quark'):
                transfers += ((quark_episode, use_transfer(QuarkTransfer)),)
            if only_provider in (None, 'guangya'):
                item, choose = playback

                def play_guangya(file):
                    adapter = GuangyaTransfer(args.cloud_cache_dir, progress, check_cancel)
                    return (adapter.transfer(file) if file['fid'] else
                            resolve_guangya_share(file, choose, adapter, check_cancel))

                transfers += ((guangya_episode, play_guangya),)
                if not episode_list([item]):
                    links = [link for field in ('vod_id', 'vod_url') if (link := guangya_share_link(item.get(field)))]
                    if links:
                        shares = {link['share'] for link in links}
                        codes = {link['code'] for link in links if link['code']}
                        if len(shares) != 1 or len(codes) > 1:
                            raise ValueError('条目中的光鸭分享地址不一致。')
                        return play_guangya({'share': links[0]['share'], 'code': next(iter(codes), ''), 'fid': None})
    if channel.direct_kind == 'CMS' and not remote(channel.api):
        check_cancel()
        if playback:
            if args.native_only:
                raise ValueError('本地 CMS 快照没有 DLL 播放入口。')
            return resolve_reference_playback(None, '', playback, progress, check_cancel, transfers=transfers)
        analyze_snapshot(channel, args, report, progress)
        return
    if jvm_only and kind == 'CMS':
        report['说明'].append('在线 CMS 频道需要启用 TVB-Core。')
        return
    if kind in SCRIPT_KINDS:
        if args.native_only:
            report['说明'].append(f'{kind} 频道需要启用参考运行时。')
            return
        check_cancel()
        progress('phase', '识别脚本载体')
        if not channel.direct_kind:
            try:
                report['载体'] = inspect_script(channel, args.timeout)
            except (OSError, ValueError) as error:
                report['载体'] = {'读取状态': '失败', '原因': scrub(error)}
    elif kind not in NATIVE_KINDS:
        report['说明'].append(f'{kind} 频道已识别，当前工具没有该格式的运行时探针。')
        return
    api = channel.api
    site = {**channel.site, 'key': channel.key or 'probe', 'type': int(channel.site['type'])}
    ext = ext_argument(args.source_ext or site.get('ext') or '', channel.base)
    ext = ext if isinstance(ext, str) else encode_json(ext)
    script_api = None
    if channel.direct_kind in SCRIPT_KINDS:
        try:
            script_api, ext, report['载体'] = prepare_direct_script(channel, folder, args.timeout, ext, args.js_engine)
        except (OSError, ValueError) as error:
            report['载体'] = {'读取状态': '无法准备脚本', '原因': scrub(error)}
            report['说明'].append(scrub(error))
            return
    site['ext'] = ext
    report['频道']['ext 字节数'] = len(ext.encode())
    jar, class_hint = None, args.class_name or ''
    check_cancel()
    if kind == 'JAR/DEX':
        try:
            progress('phase', '读取 JAR / DEX')
            report['载体'] = {}
            jar, report['JAR 分层检查'] = prepare_jar(channel, args.jar, folder, args.timeout,
                                                    report['载体'], args.cache_dir)
            files = report['_carrier_files'] = {}
            if '本地缓存路径' not in report['载体']:
                files['本地缓存路径'] = jar
            if '旁载 DEX JAR' in report['JAR 分层检查']:
                files['旁载 DEX 缓存路径'] = folder / 'payload-dex' / (report['载体']['SHA256'] + '.jar')
        except (OSError, ValueError) as error:
            report['说明'].append('载体准备失败。' + scrub(error))
            if args.native_only or not api.startswith('csp_') or args.jar or channel.default_jar or site.get('jar'):
                return
        if jar and report['载体']['格式'] in ('DEX JAR', 'DEX'):
            report['_inventory_jar'] = jar
        if jar and report['载体']['格式'] == 'DEX':
            container = folder / 'runtime-input.jar'
            with ZipFile(container, 'w') as archive:
                archive.write(jar, 'classes.dex')
            report['载体']['运行时载体'] = '裸 DEX 临时封装为 JAR（classes.dex）'
            jar = container
        if jar and channel.direct_kind and report['载体']['格式'] == 'class JAR':
            candidates = sorted(entry[:-6].replace('/', '.') for entry in jar_entries(jar)
                                if re.fullmatch(r'com/github/catvod/spider/[\w]+\.class', entry))
            report['频道']['候选入口类'] = candidates
            if not class_hint and len(candidates) == 1:
                class_hint = candidates[0]
                report['频道']['推断入口类'] = class_hint
            elif not class_hint and len(candidates) > 1:
                report['说明'].append('JAR 有多个候选入口类。自动发现未命中时，可在高级参数或 --class-name 指定。')
        if not class_hint and api.startswith('csp_'):
            class_hint = api[4:].split('?', 1)[0]
        site.update(api='csp_' + class_hint if class_hint else str(jar), type=3, jar=str(jar))
    elif kind in ('HTTP', 'CMS'):
        site['api'] = resolve(channel.base, api)
    config = {'sites': [site]}
    if '推断入口类' not in report['频道']:
        report['频道']['声明类'] = class_hint or None

    check_cancel()
    with contextlib.ExitStack() as stack:
        native = None
        helper = None
        early_catalog = []
        publish_lock = threading.Lock()
        done = threading.Event()
        main_ready = threading.Event()
        native_warm = {'状态': '未执行'}
        class_only = (channel.direct_kind == 'JAR/DEX' and jar and
                      report['载体']['格式'] == 'class JAR' and not args.native_only)
        reference_only = jvm_only or class_only or (playback and not args.native_only)
        if class_only:
            report['说明'].append('此 class JAR 使用 JVM 分析。TVBoxCore 原生入口需要 DEX 字节码。')
        if kind in NATIVE_KINDS and (kind != 'JAR/DEX' or jar) and not reference_only:
            try:
                if not args.dll.is_file():
                    raise ValueError('未找到 TVBoxCore.dll，请在高级参数或 --dll 指定')
                report['DLL SHA256'] = sha256_file(args.dll)
                native_log = folder / 'native.log'
                proxy_relay = relay
                if proxy_relay is None and kind == 'JAR/DEX':
                    # Proxy-dependent carriers can run their host check in init, even for catalog/search.
                    proxy_relay = PlaybackRelay()
                    stack.callback(proxy_relay.close)
                cookies = relay.cloud_cookies if relay else load_cloud_cookies(args, report)
                python = Path(sys.executable)
                if python.name.lower() == 'pythonw.exe':
                    python = python.with_name('python.exe')
                native_session = Session([python, '-S', Path(__file__).with_name('source_probe_runtime.py'),
                                          args.dll.resolve()], Path(os.devnull) if cookies else folder / 'native-stderr.log',
                                         cwd=folder, dialog_handler=dialog_handler if playback else None,
                                         check_cancel=check_cancel)
                stack.callback(native_session.close)
                native = Probe(native_session, None if cookies else native_log, args.timeout, [ext], private=bool(cookies))
                progress('phase', 'DLL 加载与初始化')
                if (getattr(args, 'race_home_preview', False) and args.native_only and kind == 'JAR/DEX'
                        and str(site.get('searchable', 1)) != '0' and args.workers > 1
                        and relay is None and not playback and not getattr(args, 'search_only', False)
                        and not getattr(args, 'latency_only', False)):
                    helper = threading.Thread(target=preview_slow_home, daemon=True, args=(
                        args, folder, python, config, ext, cookies, check_cancel, done, main_ready,
                        early_catalog, publish_lock, progress, proxy_relay))
                    helper.start()
                    stack.callback(helper.join)
                    stack.callback(done.set)
                native_warm, _ = warm_native(native, args, folder, report, config, ext, cookies, relay,
                                             approval, check_cancel, proxy_relay=proxy_relay)
                if cookies and '网盘 Cookie 缓存' in report and native_warm['状态'] == '通过':
                    report['网盘 Cookie 缓存']['DLL 已接收'] = True
            except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
                if args.native_only or playback or kind == 'CMS':
                    raise
                native_warm = {'状态': '失败', '原因': scrub(error)}
        for event in native_warm.get('证据', []):
            match = re.search(r' L([\w/$]+);$', event)
            if match:
                report['频道']['DLL 实际类'] = match[1].replace('/', '.')
        native = native if native_warm['状态'] == '通过' else None
        if playback:
            if reference_only:
                jvm, warm = start_reference(channel, args, folder, report, progress, stack, ext, jar, class_hint, script_api)
                if jvm is None:
                    raise ValueError(warm.get('原因') or '参考运行时初始化失败。')
                ports = [relay.port]
                if isinstance(jvm.session, Companion):
                    ports.append(urlsplit(jvm.session.url).port)
                result = resolve_reference_playback(jvm, ext, playback, progress, check_cancel,
                                          transfers=transfers, vip_flags=vip_flags, protected_proxy_ports=ports,
                                          baidu_resolver=baidu_resolver, aliyun_resolver=aliyun_resolver)
                if isinstance(jvm.session, Companion):
                    address = stream_url(result[0])
                    if address.hostname in ('localhost', '127.0.0.1') and address.port == urlsplit(jvm.session.url).port:
                        relay.keep_reference = True
                        relay.resources.callback(stack.pop_all().close)
            else:
                if native is None:
                    raise ValueError(native_warm.get('原因') or '原生运行时初始化失败。')
                try:
                    result = resolve_dll_playback(native, playback, progress, check_cancel, vip_flags)
                except PlaybackAuthError:
                    if status := report.get('频道网盘配置'):
                        raise PlaybackAuthError(f'频道拒绝播放。{status}') from None
                    raise
                native_url = relay.rewrite_native_proxy(result[0])
                if native_url != result[0]:
                    result = native_url, result[1]
                # A Spider-owned loopback listener lives in the native worker too.
                if urlsplit(native_url).hostname in ('localhost', '127.0.0.1', '::1'):
                    relay.keep_reference = True
                if relay.is_native(native_url) or relay.keep_reference:
                    relay.session = native_session
                    relay.timeout = args.timeout
                    relay.resources.callback(stack.pop_all().close)
            return result
        search_only = getattr(args, 'search_only', False)
        preview = {}
        latency_only = getattr(args, 'latency_only', False)
        if native and not args.native_only and not search_only and not latency_only and getattr(args, 'preview_native_home', False):
            methods = [('homeContent', [1])]
            if kind not in ('CMS', 'HTTP'):
                methods.append(('homeVideoContent', []))
            for method, values in methods:
                check_cancel()
                progress('phase', METHODS[method])
                preview[method] = native.call(method, values)
                progress('content', (METHODS[method], (preview[method][1], None)))
                if object_list(preview[method][1], 'list'):
                    break
        check_cancel()
        jvm, jvm_warm = (None, {'状态': '未执行'}) if args.native_only else start_reference(
            channel, args, folder, report, progress, stack, ext, jar, class_hint, script_api)
        stages.append({'阶段': METHODS['__warm__'], '方法': 'load_config / __warm__',
                       'DLL': native_warm, 'JVM': jvm_warm,
                       '差分': stage_verdict(native_warm['状态'], jvm_warm['状态'])})
        progress('stage', stages[-1])
        jvm = jvm if jvm_warm['状态'] == '通过' else None
        if not (native or jvm):
            return

        can_recover_catalog = bool(args.native_only and native and kind == 'JAR/DEX'
                                   and str(site.get('searchable', 1)) != '0')

        def call(method, parameters, dll_input=(), jvm_input=(), content_label=''):
            check_cancel()
            progress('phase', METHODS[method])
            native_result = preview.get(method)
            if method == 'homeContent' and native and args.native_only and not latency_only and not search_only and not can_recover_catalog:
                native_result = load_native_home(native, check_cancel, progress)
            documents = compare_stage(method, parameters, native, jvm, dll_input, jvm_input, ext, stages, progress,
                                      native_result=native_result, requested_flag=getattr(args, 'flag', None))
            if content_label:
                progress('content', (content_label, documents))
            return documents

        if latency_only:
            home = call('homeContent', {'filter': True}, [1], content_label='首页')
            if kind not in ('CMS', 'HTTP') and not any(map(is_home_response, home)):
                call('homeVideoContent', {}, content_label='首页推荐')
            return

        home, video = (None, None), (None, None)
        categories = []
        category_names = {}
        if not search_only:
            main_ready.set()
            try:
                home = call('homeContent', {'filter': True}, [1], content_label='' if helper else '首页')
                if helper:
                    with publish_lock:
                        done.set()
                        progress('content', ('首页', home))
            finally:
                done.set()
                if helper:
                    helper.join()
            if kind not in ('CMS', 'HTTP'):
                video = call('homeVideoContent', {}, content_label='首页推荐')
            if (can_recover_catalog and not native.stopped and not any(map(is_home_response, home))
                    and not any(object_list(d, 'list') for d in video)):
                home_stage = next((s['DLL'] for s in reversed(stages) if s['方法'] == 'homeContent'), {})
                if retryable_home_failure(home_stage):
                    catalog = next(iter(early_catalog), None)
                    if not catalog:
                        listing, _ = call('searchContent', {'目录恢复': True, '页': '1'}, ['', 0, '1'])
                        catalog = recovery_catalog(listing)
                    if catalog:
                        home = (catalog, None)
                        if not early_catalog:
                            progress('content', ('备用目录', home))
                        report['说明'].append('首页请求失败，备用目录来自当前频道的空关键词列表。')
                    elif not native.stopped and stages[-1]['DLL'].get('状态') == 'JSON':
                        home = call('homeContent', {'filter': True, '目录恢复后重试': True}, [1], content_label='首页')
            category_names = {str(row['type_id']): str(row.get('type_name') or row['type_id'])
                              for document in reversed(home) for row in object_list(document, 'class')
                              if row.get('type_id') is not None}
            categories = args.category or list(dict.fromkeys(first_ids(home, 'class', 'type_id')))[:args.categories]
        category_results = []
        for index, category in enumerate(categories, 1):
            category_results.append(call(
                'categoryContent', {'分类 ID 指纹': digest(category), '页': args.page,
                                    '筛选键': sorted(args.extend)},
                [category, args.page, 1, encode_json(args.extend)],
                [category, args.page, urlencode(args.extend)],
                f'分类 {index} · {category_names.get(category, category)}'))
        if not categories and not search_only:
            report['说明'].append('未取得分类 ID，可用 --category 指定。')
        search = (None, None)
        if args.keyword and (str(site.get('searchable', 1)) != '0' or args.search_disabled):
            search = call('searchContent', {'关键词指纹': digest(args.keyword), '页': args.page},
                          [args.keyword, 0, args.page], [args.keyword, args.page], '搜索结果')
            empty = [can_match_catalog(doc, stages[-1][side]) for doc, side in zip(search, ('DLL', 'JVM'))]
            if any(empty) and not any(object_list(doc, 'list') for doc in search):
                for side in ('DLL', 'JVM'):
                    errors = [event for event in stages[-1][side].get('证据', [])
                              if re.search(r'WinHTTP (?:status=[45]\d\d\b|transport error=)', event)]
                    if errors:
                        report['说明'].append(f'{side} 搜索返回空列表，调用期间记录到 {errors[-1]}。')
                pages = [home, video, *category_results]
                if (search_only and getattr(args, 'search_catalog_fallback', False)
                        and not any(rate_limited(stages[-1][side]) for side in ('DLL', 'JVM'))):
                    first = call('homeContent', {'filter': True}, [1])
                    pages = [first]
                    category = next(iter(first_ids(first, 'class', 'type_id')), None)
                    if category is not None and not any(rate_limited(stages[-1][side]) for side in ('DLL', 'JVM')):
                        pages.append(call('categoryContent', {'分类 ID 指纹': digest(category), '页': '1'},
                                          [category, '1', 1, '{}'], [category, '1', '']))
                matches = tuple(catalog_matches(args.keyword, [page[i] for page in pages]) if empty[i] else None
                                for i in range(2))
                if any(object_list(doc, 'list') for doc in matches):
                    progress('content', (CATALOG_MATCH, matches))
                    report['说明'].append('目录片名匹配来自本次读取的首页、推荐或分类页，单独展示，保留原始搜索结果。')
        if search_only:
            return
        pages = [('category', *pair) for pair in category_results]
        pages.extend([('search', *search), ('home_video', *video), ('home', *home)])
        folder_path = getattr(args, 'folder_path', ())
        samples = [] if folder_path else detail_samples(pages, args.detail_id)
        if folder_path:
            report['说明'].append('按分类页目录序号抽测 ' + ','.join(map(str, folder_path)))
        if not samples and args.native_only and native and not native.stopped:
            def read_folder(folder_id, depth):
                if native.stopped:
                    return None
                page, _ = call('categoryContent', {'目录 ID 指纹': digest(folder_id), '页': '1', '深度': depth},
                               [folder_id, '1', 1, '{}'], content_label='子目录')
                return page

            rows = (row for source, doc, _ in pages if not folder_path or source == 'category'
                    for row in object_list(doc, 'list'))
            samples = folder_detail_samples(rows, read_folder, categories, path=folder_path)
        requested_sample = getattr(args, 'detail_sample', None)
        if requested_sample:
            samples = islice(samples, requested_sample - 1, requested_sample)
        number = 0
        saw_rows = False
        for number, (sample, origin, source) in enumerate(samples, requested_sample or 1):
            details = call('detailContent', {'ID 指纹': digest(sample), '来源': origin,
                                             '样本': number, '目录来源': source},
                           [sample], [sample], '详情')
            saw_rows |= any(object_list(side, 'list') for side in details)
            playback, playback_origin = same_input(*(list(episodes(doc, args.flag)) for doc in details))
            if playback or all(stages[-1][side]['状态'] == '未执行' for side in ('DLL', 'JVM')):
                break
            if any(rate_limited(stages[-1][side]) for side in ('DLL', 'JVM')):
                report['说明'].append('详情调用期间收到 HTTP 429，停止追加详情抽样。')
                break
        if not number:
            reason = (f'抽样页面没有第 {requested_sample} 个不同的非目录 ID' if requested_sample
                      else '抽样页面没有有效的非目录 ID')
            report['未执行阶段'] = {'详情': reason, '播放地址': '未取得详情'}
            report['说明'].append('未取得详情 ID，可用 --detail-id 指定。')
            return
        if requested_sample:
            report['说明'].append(f'只测试第 {requested_sample} 个详情样本，其他样本未执行。')
        elif number > 1 and playback:
            report['说明'].append(f'播放输入来自第 {number} 个详情样本，前面的样本未取得匹配剧集。')
        if playback:
            sample_lines = getattr(args, 'probe_cloud_lines', False) and args.native_only and not args.flag
            paired = cloud_preview_sample(details[0], playback) if sample_lines else None
            lines = _cloud_samples(details[0], playback, paired) if sample_lines else [playback]
            for line_number, (flag, play_id) in enumerate(lines, 1):
                values = [flag, play_id, vip_flags]
                parameters = {'线路': scrub(flag), 'ID 指纹': digest(play_id), '来源': playback_origin,
                              'flags 指纹': digest(vip_flags), **cloud_line_input(flag, play_id, report)}
                document, _ = call('playerContent', parameters, values, values)
                reply = stages[-1]['DLL']
                if (getattr(args, 'probe_original_media', False) and reply['状态'] == 'JSON'
                        and not rate_limited(reply) and '原画' in flag.replace('畫', '画')):
                    progress('phase', '原画首段和中段抽测')
                    if proxy_relay is not None:
                        proxy_relay.session = native_session
                        proxy_relay.timeout = args.timeout
                    audit = probe_original(cloud_provider(flag), document, check_cancel, native_relay=proxy_relay)
                    report.setdefault('原画媒体抽测', []).append({'线路序号': line_number, **audit})
                    if any(step.get('http') == 429 for step in audit.get('请求', [])):
                        report['说明'].append('原画抽测收到 HTTP 429，停止追加线路抽样。')
                        break
                if getattr(args, 'probe_public_media', False) and reply['状态'] == 'JSON':
                    if rate_limited(reply):
                        report['公开媒体首读'] = {'状态': '未执行', '原因': '播放请求期间收到 HTTP 429'}
                    elif cloud_provider(flag):
                        report['公开媒体首读'] = {'状态': '未执行', '原因': '线路名称与网盘标识匹配，未作公开媒体抽测'}
                    else:
                        progress('phase', '公开媒体首读')
                        if proxy_relay is not None:
                            proxy_relay.session = native_session
                            proxy_relay.timeout = args.timeout
                        report['公开媒体首读'] = probe_public(document, check_cancel, native_relay=proxy_relay)
                if paired == (flag, play_id):
                    found = reply['状态'] == 'JSON' and bool(reply.get('结果', {}).get('地址'))
                    reply['同集普画'] = True
                    if found and getattr(args, 'probe_preview_media', False) and not rate_limited(reply):
                        progress('phase', '同集普画媒体首读')
                        report['普画媒体首读'] = probe_preview(cloud_provider(flag), document, check_cancel)
                    else:
                        report['说明'].append('同集普画抽测' + ('取得播放地址，未验证媒体。' if found else '未取得播放地址。'))
                if rate_limited(stages[-1]['DLL']):
                    report['说明'].append('播放调用期间收到 HTTP 429，停止追加线路抽样。')
                    break
                if any(step.get('http') == 429 for step in report.get('普画媒体首读', {}).get('请求', [])):
                    report['说明'].append('普画媒体首读收到 HTTP 429，停止追加线路抽样。')
                    break
                if native and native.stopped:
                    break
        else:
            report['未执行阶段'] = {'播放地址': '未取得匹配线路的剧集 ID'}
            if not saw_rows:
                report['说明'].append('已尝试的详情均未返回有效条目。')
            else:
                report['说明'].append('详情结果未提供匹配的播放线路和剧集 ID。')


def write_report(report, output, cache_dir):
    stages = report['阶段']
    first = next((stage for stage in stages if stage['差分'] not in ('一致', '单侧或未执行')), None)
    failed = next((stage for stage in stages if any(stage[side]['状态'] == '失败'
                                                   for side in ('DLL', 'JVM'))), None)
    focus = first or failed
    if focus:
        report['首个需要检查的阶段'] = {'阶段': focus['阶段'], '差分': focus['差分'],
                                     '排查入口': cause(focus)}
    output.mkdir(parents=True, exist_ok=False)
    if trace := report.pop('_jvm_trace_log', None):
        count = export_trace(trace, output / 'jvm-trace.log')
        report['JVM 调用追踪'] = {'记录数': count}
        if count:
            report['JVM 调用追踪']['文件'] = 'jvm-trace.log'
    if files := report.pop('_carrier_files', {}):
        for key, source in files.items():
            data = source.read_bytes()
            digest = fingerprint(data)
            cached = (cache_dir if cache_dir is not None else output / 'carriers') / digest / (digest + source.suffix)
            if checked_carrier(cached) is None:
                atomic_cache_write(cached, data)
            report['载体'][key] = str(cached)
    inventory = report.pop('_dex_inventory', None)
    if inventory is not None:
        (output / 'dex-inventory.json').write_text(
            json.dumps(inventory, ensure_ascii=False, indent=2), encoding='utf-8')
    (output / 'report.json').write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding='utf-8')
    channel = report['频道']
    lines = [f"# {channel['名称']} 频道分析", '',
             f"频道键 **{channel['键']}** · {channel['类型']} · {channel['层级']}", '',
             '业务调用可能访问在线站点。差异需结合请求证据或固定响应确认。播放阶段检查地址解析。', '']
    if focus:
        lines.extend([f"**首个需要检查的阶段** {focus['阶段']} · {cause(focus)}", ''])
    for name in ('频道', '载体'):
        if name in report:
            lines.extend([f'## {name}', ''])
            lines.extend(f'- **{key}** {value}' for key, value in report[name].items() if value is not None)
            lines.append('')
    if inspections := report.get('JAR 分层检查'):
        lines.extend(['## JAR 分层检查', '',
                      '| 载体 | 容器 | DEX | 字符串 | 加载信号 | Native | 建议路径 |',
                      '|---|---|---|---|---|---|---|'])
        lines.extend(markdown_row(label, inspection) for label, inspection in inspections.items())
        lines.append('')
    if 'DLL SHA256' in report:
        lines.extend([f"**DLL SHA256** {report['DLL SHA256']}", ''])
    if cache := report.get('网盘 Cookie 缓存'):
        names = '、'.join(cache['已读取']) or '无'
        state = '是' if cache['DLL 已接收'] else '否'
        lines.extend([f'**网盘 Cookie 缓存** 已读取：{names}；DLL 已接收：{state}。', ''])
    if cloud_config := report.get('频道网盘配置'):
        lines.extend([f'**频道网盘配置** {cloud_config}', ''])
    if engine := report.get('参考运行时'):
        lines.extend([f'**参考运行时** {engine}', ''])
    if trace := report.get('JVM 调用追踪'):
        count = trace['记录数']
        description = f'[jvm-trace.log](jvm-trace.log) · {count} 条' if count else '本次没有捕获到 JVM 调用'
        lines.extend([f'**JVM 调用追踪** {description}', ''])
    if reference_error := report.get('XiugouTV 初始化'):
        lines.extend(['**XiugouTV 初始化** ' + encode_json(reference_error), ''])
    lines.extend(['## 调用结果', '', '| 阶段 | DLL | 参考运行时 | 差分 |',
                  '|---|---|---|---|'])
    lines.extend(f"| {row['阶段']} | {row['DLL']['状态']} | {row['JVM']['状态']} | {row['差分']} |"
                 for row in stages)
    for row in stages:
        lines.extend(['', f"### {row['阶段']} · {row['方法']}", ''])
        if row.get('输入'):
            lines.append('- **同一调用输入** ' + encode_json(row['输入']))
        for name in ('DLL', 'JVM'):
            result = row[name]
            if len(result) > 1:
                label = '参考运行时' if name == 'JVM' else name
                lines.append(f'- **{label}** ' + encode_json(result))
        for diff in row.get('字段差异', []):
            lines.append('- **字段差异** ' + encode_json(diff))
    for label in ('原画媒体抽测', '普画媒体首读', '公开媒体首读'):
        if media := report.get(label):
            lines.extend(['', '## ' + label, '', encode_json(media)])
    lines.extend(['', '## 范围与遗漏', ''])
    lines.extend(f'- {name}未执行：{why}。' for name, why in report.get('未执行阶段', {}).items())
    lines.extend('- ' + note for note in report['说明'])
    lines.append('- 播放器实际播放未执行。')
    (output / 'report.md').write_text('\n'.join(lines) + '\n', encoding='utf-8')


def folder_ordinals(value):
    if not re.fullmatch(r'[1-9][0-9]{0,4}(?:,[1-9][0-9]{0,4}){0,2}', value):
        raise argparse.ArgumentTypeError('请填写一至三层目录序号，从 1 起，用英文逗号分隔')
    return tuple(map(int, value.split(',')))


def positive(value):
    number = float(value)
    if not 0 < number <= 300:
        raise argparse.ArgumentTypeError('请输入 0–300 秒之间的超时')
    return number


def default_output():
    return ROOT / 'build/source-analysis' / datetime.now().strftime('%Y%m%d-%H%M%S-%f')


def check_nothing():
    pass


def supports_channel_search(channel, *, native=True, jvm=True):
    kind = channel.kind
    return ((native and kind in NATIVE_KINDS or jvm and kind in SCRIPT_KINDS | {'JAR/DEX', 'HTTP'})
            and channel.site.get('searchable', 1) not in (0, '0')
            and not (channel.direct_kind == 'CMS' and not remote(channel.api)))


def channel_latency_runtime(channel, *, native, jvm):
    if channel.direct_kind == 'CMS' and not remote(channel.api):
        return None
    if native and channel.kind in NATIVE_KINDS:
        return 'native'
    if jvm and channel.kind in SCRIPT_KINDS | {'JAR/DEX', 'HTTP'}:
        return 'jvm'
    return None


def is_home_response(document):
    return isinstance(document, dict) and any(isinstance(document.get(key), list) for key in ('class', 'list'))


def measure_channel_latency(channel, args, check_cancel):
    """Time the first valid homepage response in a fresh session, including initialization."""
    mode = channel_latency_runtime(channel, native=not args.jvm_only, jvm=not args.native_only)
    if mode is None:
        return None, '所选运行时不支持此频道，或频道是本地快照。'
    args = argparse.Namespace(**vars(args))
    args.jvm_only, args.native_only = mode == 'jvm', mode == 'native'
    args.latency_only, args.jvm_trace = True, False
    report = {'阶段': [], '频道': {}, '说明': []}
    elapsed = None

    def capture(event, data):
        nonlocal elapsed
        if event == 'content' and any(map(is_home_response, data[1])):
            elapsed = max(1, round((time.monotonic() - started) * 1000))

    check_cancel()
    try:
        with tempfile.TemporaryDirectory(prefix='tvbox-latency-') as temp:
            started = time.monotonic()
            analyze(channel, args, Path(temp), report, capture, check_cancel)
    except (OSError, ValueError, RuntimeError) as error:
        return None, scrub(error)
    check_cancel()
    if elapsed is not None:
        return elapsed, ''
    for stage in reversed(report['阶段']):
        result = stage['DLL' if mode == 'native' else 'JVM']
        if reason := result.get('原因'):
            if reason != '运行时会话已结束':
                return None, scrub(reason)
    return None, '未取得有效的首页响应。'


def search_channel(channel, args, check_cancel):
    """Run the existing search path without calculating DEX inventory or writing a report per channel."""
    report = {'阶段': [], '频道': {}, '说明': []}
    documents = (None, None)

    def capture(event, data):
        nonlocal documents
        if event == 'content' and data[0] == '搜索结果':
            documents = data[1]

    check_cancel()
    with tempfile.TemporaryDirectory(prefix='tvbox-search-') as temp:
        analyze(channel, args, Path(temp), report, capture, check_cancel)
    documents = tuple(doc if isinstance(doc, dict) and isinstance(doc.get('list'), list) else None
                      for doc in documents)
    if any(doc is not None for doc in documents):
        return documents, ''
    for stage in reversed(report['阶段']):
        reasons = [stage[side].get('原因') for side in ('DLL', 'JVM')]
        if reason := next((reason for reason in reasons if reason), None):
            return documents, scrub(reason)
    reason = next((note for note in reversed(report['说明']) if note != '没有可复用的网盘 Cookie。'), '')
    return documents, scrub(reason) if reason else '未取得有效的搜索响应。'


def run_analysis(selected, args, notes, output, progress, check_cancel=check_nothing):
    report = {'频道': {'名称': scrub(selected.name), '键': scrub(selected.key), '类型': selected.kind,
                       '层级': ' / '.join(map(scrub, selected.branch))}, '阶段': [], '说明': list(notes)}
    output = output.resolve()
    with tempfile.TemporaryDirectory(prefix='tvbox-channel-') as temp:
        folder = Path(temp)
        try:
            with contextlib.ExitStack() as stack:
                relay = approval = None
                if pinned := getattr(args, 'cloud_jar_sha256', None):
                    relay = PlaybackRelay(load_cloud_cookies(args, report))
                    stack.callback(relay.close)

                    def approval(digest, _fields):
                        return digest == pinned

                analyze(selected, args, folder, report, progress, check_cancel, relay=relay, approval=approval)
            if not getattr(args, 'jvm_only', False) and (jar := report.get('_inventory_jar')):
                check_cancel()
                progress('phase', '枚举 DEX 类与方法')
                add_dex_inventory(jar, args, report)
        except AnalysisCancelled:
            report['说明'].append('分析已停止。报告保留已经完成的阶段。')
            report['已停止'] = True
        except (OSError, ValueError, RuntimeError) as error:
            report['说明'].append('分析中断。' + scrub(error))
            report['分析中断'] = True
        if getattr(args, 'probe_preview_media', False):
            report.setdefault('普画媒体首读', {'状态': '未执行', '原因': '未取得可抽测的同集普画地址'})
        if getattr(args, 'probe_original_media', False):
            report.setdefault('原画媒体抽测', [{'状态': '未执行', '原因': '未取得可抽测的原画地址'}])
        if getattr(args, 'probe_public_media', False):
            report.setdefault('公开媒体首读', {'状态': '未执行', '原因': '未取得可抽测的公开地址'})
        report.pop('_inventory_jar', None)
        write_report(report, output, args.cache_dir)
    return report


def run_playback(channel, args, executable, item, choose, progress, check_cancel, *, approval=None,
                 diagnostic_path=None, dialog_handler=None):
    report = {'阶段': [], '频道': {}, '说明': []}
    diagnostics = {'engine': 'TVB-Core' if args.native_only else 'JVM', 'phase': 'prepare', 'outcome': 'failed'}
    phases = {'读取 JAR / DEX': 'carrier', 'DLL 加载与初始化': 'runtime', '启动 XiugouTV Companion': 'runtime',
              '核对并清理阿里云盘 TVbox-Core': 'aliyun_workspace',
              '转存选定原文件到阿里云盘 TVbox-Core': 'aliyun_transfer',
              '获取阿里云盘原文件下载地址': 'aliyun_download_url',
              '读取阿里云盘分享目录': 'aliyun_catalog', '恢复阿里云盘登录并解析 HLS 预览': 'aliyun_preview',
              '准备 MisaTV JVM 对照': 'runtime', '读取播放目录': 'folder', '读取播放线路': 'detail', '解析播放地址': 'player'}

    def track(event, data):
        if event == 'phase' and data in phases:
            diagnostics['phase'] = phases[data]
        if event == 'phase' and data in ('使用条目媒体直链', '解析超时后验证条目媒体直链'):
            diagnostics['episode_url_fallback'] = True
        if event == 'phase' and data == PREVIEW_FOUND:
            diagnostics['same_file_preview'] = 'resolved'
        if event == 'phase' and data == '取得网页播放媒体地址':
            diagnostics['webpage_media_found'] = True
        if event == 'phase' and data == '恢复 Spider 加速代理上游地址':
            diagnostics['spider_acceleration_unwrapped'] = True
        progress(event, data)

    cookies = load_cloud_cookies(args, report) if args.native_only else []
    cache = (CloudCache(args.cloud_cache_dir)
             if args.native_only and getattr(args, 'reuse_cloud_cookies', False) else None)
    relay = PlaybackRelay(cookies, workers=int(getattr(args, 'workers', 1)))

    def show_dialog(spec):
        return dialog_handler(describe_channel_cloud_choices(spec, cache))

    retain = False
    try:
        folder = Path(relay.resources.enter_context(tempfile.TemporaryDirectory(prefix='tvbox-playback-')))
        result = analyze(channel, args, folder, report, track, check_cancel,
                         playback=(item, choose), relay=relay, approval=approval,
                         dialog_handler=show_dialog if dialog_handler else None)
        if result is None:
            raise ValueError(report['说明'][-1] if report['说明'] else '未取得播放地址。')
        url, headers = result
        needs_relay = bool(headers or not direct_media_url(url) or relay.is_native(url)
                           or urlsplit(url).path.lower().endswith(('.m3u8', '.m3u'))
                           or playback_cookie_header(cookies, url))
        if not args.native_only and (decision := baidu_direct_handoff(result, check_cancel)):
            diagnostics['baidu_handoff'] = decision
            needs_relay = decision['mode'] != 'direct'
            if not needs_relay:
                progress('phase', '百度原始入口已通过首读与拖动验证，交由播放器直连')
        if args.native_only:
            if needs_relay:
                url = relay.register(url, headers)
        elif isinstance(result, QuarkOriginalSource):
            diagnostics['phase'] = 'quark_original_verify'
            progress('phase', '验证夸克原文件首读及非零位置读取')
            url = quark_original_handoff(relay, result, check_cancel)
            needs_relay = True
            diagnostics['quark_original'] = {'size_bytes': result.size, 'ranges_verified': 2, 'delivery': 'authenticated_relay'}
        elif isinstance(result, AliyunOriginalSource):
            diagnostics['phase'] = 'aliyun_original_verify'
            progress('phase', '验证阿里云盘原文件首读及非零位置读取')
            try:
                verify_original(url, {}, result.size, check_cancel)
            except AliyunOriginalError:
                url = relay.register(url, headers, scope=aliyun_original_url)
                verify_original(url, {}, result.size, check_cancel, scoped=False)
                needs_relay = True
            else:
                needs_relay = False
            diagnostics['aliyun_original'] = {'size_bytes': result.size, 'ranges_verified': 2,
                                               'delivery': 'relay' if needs_relay else 'direct'}
        elif isinstance(result, AliyunPreviewSource):
            diagnostics['phase'] = 'aliyun_hls_verify'
            progress('phase', '验证阿里云盘 HLS 首段和中段')
            url = relay.register(url, headers, scope=aliyun_cdn_url)
            diagnostics['aliyun_preview'] = verify_aliyun_relay(url, check_cancel)
            needs_relay = True
        elif needs_relay:
            url = relay.register(url, headers)
        check_cancel()
        diagnostics['phase'] = 'potplayer'
        if needs_relay:
            relay.warm_entry(url)
        launch_potplayer(executable, url)
        diagnostics['outcome'] = 'handed_off'
        retain = needs_relay or relay.keep_reference
        return relay if retain else None
    except AnalysisCancelled:
        diagnostics['outcome'] = 'cancelled'
        raise
    except Exception as error:
        diagnostics['error_type'] = type(error).__name__
        message = str(error)
        if match := UPSTREAM_EMPTY_RESPONSE.fullmatch(message):
            diagnostics['upstream_http_status'] = int(match[1])
        if diagnostics['phase'] == 'quark_original_verify':
            match = re.fullmatch(r'夸克原文件 Range 请求返回 HTTP ([1-5][0-9]{2})。', message)
            if match:
                diagnostics['range_http_status'] = int(match[1])
        if re.fullmatch(r'(?:detailContent|playerContent|__warm__) 超过 [0-9.]+ 秒', message):
            diagnostics['timed_out'] = True
        raise
    finally:
        if diagnostic_path is not None:
            diagnostics['time'] = datetime.now().astimezone().isoformat(timespec='seconds')
            try:
                atomic_cache_write(diagnostic_path, (json.dumps(diagnostics, indent=2) + '\n').encode('utf-8'))
            except OSError:
                pass
        if not retain:
            relay.close()


def console_progress(event, stage):
    if event == 'stage':
        dll, jvm = (stage[name]['状态'] for name in ('DLL', 'JVM'))
        print(f"  {stage['阶段']}  DLL {dll}  JVM {jvm}  {stage['差分']}", flush=True)


def quiet_progress(_event, _data):
    pass


def analysis_exit_code(report, channel, native_only):
    stages = report['阶段']
    if not stages:
        return 2
    # Only full analysis declares unmet stages. Search-only and latency probes do not.
    if report.get('未执行阶段'):
        return 1
    if channel.direct_kind == 'CMS' and not remote(channel.api):
        return int(stages[0]['JVM']['状态'] != 'JSON')
    reference_only = (channel.kind in SCRIPT_KINDS or
                      (channel.direct_kind == 'JAR/DEX' and not native_only and
                       report.get('载体', {}).get('格式') == 'class JAR'))
    side = 'JVM' if reference_only else 'DLL'
    details = [row[side] for row in stages if row.get('方法') == 'detailContent']
    # Older reports only recorded row counts, not whether a usable episode was present.
    if details and not any(row.get('匹配剧集数', row.get('结果', {}).get('条目数', 0)) > 0 for row in details):
        return 1
    if reference_only:
        return int(report.get('分析中断', False) or any(
            row['JVM']['状态'] in ('失败', '未执行') for row in stages))
    reference_missing = (channel.kind == 'JAR/DEX' and not native_only and
                         stages[0]['JVM']['状态'] == '未执行')
    failed_stage = any(stage['DLL']['状态'] in ('失败', '未执行') or
                       stage['差分'] not in ('一致', '单侧或未执行') for stage in stages)
    return int(reference_missing or failed_stage or report.get('分析中断', False))


def main():
    sys.stdout.reconfigure(errors='backslashreplace')
    parser = argparse.ArgumentParser(description='递归展开 TVBox 订阅并对照分析选中的频道')
    parser.add_argument('source', help='订阅、JAR、DEX、JS、Python 或 CMS 的 HTTP(S) 地址或文件路径')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--list', action='store_true', help='仅列频道')
    mode.add_argument('--channel', help='频道编号、唯一 key 或唯一名称。省略时手动选择')
    parser.add_argument('--json', action='store_true', help='无交互的 JSON 输出，配合 --list 或 --channel')
    parser.add_argument('--dll', type=Path, default=DEFAULT_DLL)
    parser.add_argument('--cache-dir', help='缓存根目录，默认使用高级参数保存的路径')
    parser.add_argument('--cloud-cache-dir', help='网盘缓存目录，默认使用高级参数保存的路径')
    parser.add_argument('--no-cloud-cookies', action='store_true', help='本次不使用已保存的网盘 Cookie')
    parser.add_argument('--cloud-jar-sha256', type=str.lower,
                        help='允许指定 SHA-256 的可信 JAR 在本次分析初始化时读取适用的网盘 Cookie')
    parser.add_argument('--reference', choices=('auto', 'xiugou', 'misatv'), default='auto',
                        help='JAR 参考运行时，auto 先用 XiugouTV，再尝试 MisaTV')
    parser.add_argument('--jar', help='覆盖载体，例如本地缓存的原始 JAR')
    parser.add_argument('--class-name', help='覆盖 Spider 入口类')
    parser.add_argument('--ext', dest='source_ext', help='覆盖源扩展 ext')
    parser.add_argument('--js-engine', help='直接加载 drpy 规则时使用的 drpy2.js 引擎地址')
    parser.add_argument('--jvm-runtime', type=Path, help='MisaTV 的 jvm/版本号 目录')
    parser.add_argument('--jvm-jar', type=Path, help='手动指定 JVM 对照 JAR')
    parser.add_argument('--jvm-companion', type=Path, help='手动指定 MisaTV 配套 class 或 DEX JAR')
    parser.add_argument('--jvm-trace', action='store_true', help='记录 JAR 参考 JVM 的调用过程')
    parser.add_argument('--jvm-trace-java', type=Path, help='修狗 TV 追踪专用的完整 Java 21 可执行文件')
    parser.add_argument('--jvm-trace-payloads', type=Path, help='修狗 TV 可复用的本地配套 JAR 缓存目录')
    parser.add_argument('--native-only', action='store_true')
    parser.add_argument('--raw-spider', action='store_true', help='禁用原生 DLL 的公开播放补充解析和首页 JSON 修复')
    parser.add_argument('--category', action='append', help='指定分类 ID，可重复')
    parser.add_argument('--categories', type=int, default=3, help='首页自动抽测的分类数，默认 3')
    parser.add_argument('--folder-path', type=folder_ordinals, default=(),
                        help='原生模式按分类页合并后的目录序号逐层取样，例如 2,1,3。最多三层，不回退到其他目录')
    parser.add_argument('--extend', default='{}', help='分类筛选参数 JSON 字符串字典')
    parser.add_argument('--page', default='1')
    parser.add_argument('--keyword', default='地球', help='搜索词，空字符串跳过')
    parser.add_argument('--search-disabled', action='store_true', help='也测试标记为不可搜索的频道')
    detail_selection = parser.add_mutually_exclusive_group()
    detail_selection.add_argument('--detail-id', help='手动固定详情 ID')
    detail_selection.add_argument('--detail-sample', type=int, choices=(1, 2, 3),
                                  help='只测自动选出的第几个不同详情样本，不需要填写真实 ID')
    parser.add_argument('--flag', help='手动选择播放线路')
    parser.add_argument('--probe-cloud-lines', action='store_true',
                        help='原生分析时抽测同一详情、同一网盘的最多三条线路，优先同集普画，其余取首集，逐条保留结果')
    parser.add_argument('--probe-preview-media', action='store_true',
                        help='配合 --probe-cloud-lines 首读同集普画媒体，当前仅限夸克 HTTPS')
    parser.add_argument('--probe-original-media', action='store_true',
                        help='配合 --probe-cloud-lines 抽测 DLL 返回的夸克原画首段和中段，各 64 KiB')
    parser.add_argument('--probe-public-media', action='store_true',
                        help='原生模式首读公开媒体，需 --no-cloud-cookies，不适用于网盘线路')
    parser.add_argument('--timeout', type=positive, default=25, help='一般调用的等待秒数')
    parser.add_argument('--js-init-timeout', type=positive,
                        help=f'仅 JS 频道初始化的等待秒数（默认取 --timeout 与 {DEFAULT_JS_INIT_TIMEOUT} 中较大值）')
    parser.add_argument('--max-depth', type=int, default=8)
    parser.add_argument('--max-nodes', type=int, default=80)
    parser.add_argument('--out', type=Path, help='报告输出目录')
    args = parser.parse_args()

    def emit(code, **data):
        print(json.dumps({'exit_code': code, **data}))
        return code

    def fail(message):
        if args.json:
            return emit(2, error=message)
        parser.exit(2, f'{message}\n')

    if args.json and not (args.list or args.channel):
        return fail('--json 需要 --list 或 --channel')
    if args.folder_path and (not args.native_only or not args.channel or args.detail_id):
        return fail('--folder-path 需要 --native-only 和 --channel，且不能与 --detail-id 同用')
    if args.probe_cloud_lines and (not args.native_only or args.flag or not args.channel):
        return fail('--probe-cloud-lines 需要 --native-only、--channel，且不能与 --flag 同用')
    if args.probe_preview_media and not args.probe_cloud_lines:
        return fail('--probe-preview-media 需要 --probe-cloud-lines')
    if args.probe_original_media and not args.probe_cloud_lines:
        return fail('--probe-original-media 需要 --probe-cloud-lines')
    if args.probe_public_media and (not args.channel or not args.native_only or not args.no_cloud_cookies
                                    or args.probe_cloud_lines):
        return fail('--probe-public-media 需要 --channel、--native-only、--no-cloud-cookies，不能与 --probe-cloud-lines 同用')
    if args.cloud_jar_sha256 and (not re.fullmatch(r'[0-9a-f]{64}', args.cloud_jar_sha256)
                                or not args.native_only or not args.channel or args.no_cloud_cookies):
        return fail('--cloud-jar-sha256 需要完整 SHA-256、--native-only、--channel，且不能与 --no-cloud-cookies 同用')
    if min(args.categories, args.max_depth) < 0 or args.max_nodes < 1:
        return fail('数量和深度必须为非负整数，订阅数量至少为 1')
    try:
        args.extend = json.loads(args.extend)
        if not isinstance(args.extend, dict) or not all(isinstance(v, str) for v in args.extend.values()):
            raise ValueError()
    except ValueError:
        return fail('--extend 需要字符串键值对 JSON')
    try:
        settings = read_settings()
        advanced = settings.get('advanced')
        if isinstance(advanced, dict):
            for name in ('cache_dir', 'cloud_cache_dir'):
                if getattr(args, name) is None and isinstance(advanced.get(name), str):
                    setattr(args, name, advanced[name])
        args.cache_dir = cache_directory(args.cache_dir)
        args.cloud_cache_dir = cache_directory(args.cloud_cache_dir, DEFAULT_CLOUD_CACHE_DIR)
        args.reuse_cloud_cookies = not args.no_cloud_cookies and settings.get('cloud_reuse', True) is not False
        channels, issues, subscriptions = discover(resolve('', args.source.strip()), args.timeout,
                                                   args.max_depth, args.max_nodes, cat_import=import_cat,
                                                   retain_direct_cache=not args.list, cache_dir=args.cache_dir)
    except (OSError, ValueError) as error:
        return fail(f'入口读取失败 {scrub(error)}')

    notes = [' / '.join(map(scrub, branch)) + ' · ' + scrub(note) for branch, note in issues]
    if args.json and (args.list or not channels):
        inventory = [{'index': index, 'name': scrub(channel.name), 'key': channel.key,
                      'kind': channel.kind, 'branch': list(map(scrub, channel.branch)),
                      'subscription_id': channel.branch_id}
                     for index, channel in enumerate(channels, 1)]
        levels = [{'id': node.path, 'branch': list(map(scrub, node.branch)),
                   'transport': node.transport, 'host': scrub(node.host),
                   'http_status': node.http_status, 'bytes': node.size,
                   'redirected': node.redirected, 'channel_count': node.channel_count,
                   'live_count': node.live_count,
                   'error': scrub(node.error) if node.error else None}
                  for node in subscriptions]
        return emit(0 if channels or any(node.live_count for node in subscriptions) else 2,
                    channels=inventory, issues=notes, subscriptions=levels)
    if not args.json and not args.channel:
        for node in subscriptions:
            branch = ' / '.join(map(scrub, node.branch))
            status = f'HTTP {node.http_status}' if node.http_status is not None else node.transport
            print(f'{branch}  ·  {status}  ·  {node.channel_count} 个频道')
        previous = None
        for index, channel in enumerate(channels, 1):
            if channel.branch != previous:
                print(' / '.join(map(scrub, channel.branch)))
                previous = channel.branch
            print(f'  {index:>3}  {scrub(channel.name)} [{scrub(channel.key)}]  {channel.kind}')
        for note in notes:
            print('  订阅分支未完整读取 · ' + note)
    if args.list or not channels:
        return 0 if channels else 2

    while True:
        try:
            selection = args.channel or input('输入频道编号或 key，按回车退出 > ').strip()
        except (EOFError, KeyboardInterrupt):
            return 0
        if not selection:
            return 0
        by_key = [row for row in channels if row.key == selection]
        by_name = [row for row in channels if row.name == selection]
        number = selection.lstrip('0') or '0'
        if number.isascii() and number.isdecimal() and len(number) <= len(str(len(channels))):
            index = int(number)
            if 1 <= index <= len(channels):
                selected = channels[index - 1]
                break
        if len(by_key) == 1:
            selected = by_key[0]
            break
        if len(by_name) == 1:
            selected = by_name[0]
            break
        message = '频道不存在或 key 重复，请使用列表编号'
        if args.channel:
            return fail(message)
        print(message)

    output = (args.out or default_output()).resolve()
    if output.exists():
        return fail('报告输出目录已存在，请指定新目录')
    if not args.json:
        print(f'分析 {scrub(selected.name)}', flush=True)
    try:
        report = run_analysis(selected, args, notes, output,
                              quiet_progress if args.json else console_progress)
    except OSError as error:
        return fail(f'报告写入失败 {scrub(error)}')
    code = analysis_exit_code(report, selected, args.native_only)
    report_md, report_json = output / 'report.md', output / 'report.json'
    if args.json:
        return emit(code, report=report, report_md=str(report_md), report_json=str(report_json))
    print(f'报告 {report_md}', flush=True)
    return code


if __name__ == '__main__':
    raise SystemExit(main())

