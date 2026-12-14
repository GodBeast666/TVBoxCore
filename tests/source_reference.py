"""XiugouTV Companion and direct HTTP reference adapters."""

import base64
import json
import os
import queue
import re
import shutil
import subprocess
import tempfile
import threading
from pathlib import Path
from urllib.error import HTTPError
from urllib.parse import parse_qsl, urlencode, urlsplit, urlunsplit
from urllib.request import ProxyHandler, Request, build_opener

from source_cancellation import AnalysisCancelled, current_check, kill_on_cancel, kill_process, queue_result
from source_inventory import (TEXT_LIMIT, describe_script, encode_json, read_input,
                              remote, resolve, source_filename)
from source_probe_runtime import HIDE_CONSOLE, sha256_file


RUNTIME = Path(__file__).resolve().parents[1] / 'analyzer-runtime'
XIUGOU = RUNTIME / 'xiugou'
READY = re.compile(r'^\[COMPANION_READY\] PORT=(\d+)$')
JS_METHODS = ('home', 'category', 'detail', 'search', 'play', 'parseIframe', 'live', 'action')
DRPY_ENGINE = re.compile(r'drpy2\d?(?:\.min)?\.js', re.I)


def companion_api(channel):
    api = channel.api
    if api.startswith(('csp_', 'py_', 'js:', 'assets:', 'clan:')) or api == 'catnode':
        return api
    location = resolve(channel.base, api)
    return location if remote(location) else Path(location).as_uri()


def prepare_direct_script(channel, folder, timeout, ext, js_engine):
    location = channel.api
    final, data, status = read_input(location, timeout, TEXT_LIMIT)
    metadata = describe_script(data, status)
    if metadata['读取状态'] != '已读取':
        raise ValueError(metadata['读取状态'])
    api = final if remote(final) else Path(final).as_uri()
    filename = source_filename(final)
    if channel.kind == 'Python':
        if not filename.lower().endswith('.py'):
            script = folder / 'source.py'
            script.write_bytes(data)
            api = script.as_uri()
        return api, ext, metadata
    if channel.kind != 'JS':
        return api, ext, metadata

    text = data.decode('utf-8-sig').strip()
    if js_engine:
        engine = resolve('', js_engine)
        if not remote(engine) or not DRPY_ENGINE.fullmatch(source_filename(engine)):
            raise ValueError('drpy 规则需要 HTTP(S) 的 drpy2.js 或 drpy2.min.js 引擎地址')
        metadata['脚本契约'] = 'drpy 规则'
        return engine, api if remote(api) else text, metadata
    if DRPY_ENGINE.fullmatch(filename):
        if not ext:
            raise ValueError('这是 drpy 引擎文件，请用「源扩展 ext」或 --ext 指定规则')
        return api, ext, metadata
    try:
        document = json.loads(text)
    except ValueError:
        document = None
    if isinstance(document, dict):
        scripts = document.get('js', document)
        if isinstance(scripts, dict) and any(isinstance(scripts.get(name), str) and scripts[name].strip()
                                             for name in JS_METHODS):
            metadata['脚本契约'] = 'XiugouTV ext.js'
            return api, encode_json({'js': scripts}), metadata
    if ext:
        return api, ext, metadata
    if re.search(r'\b(?:var|let|const)\s+rule\s*=', text):
        raise ValueError('这是 drpy 规则文件，请在高级参数指定 drpy 引擎，后台用 --js-engine')
    names = '|'.join(JS_METHODS)
    if re.search(r'\b(?:getCards|getVideosByCategory)\b', text) and remote(final) and filename.lower().endswith('.js'):
        metadata['脚本契约'] = 'XPTV / NowShowTime'
        return 'csp_XPTV', final, metadata
    if re.search(rf'\b(?:function\s+(?:{names})\s*\(|(?:{names})\s*[:(]|exports\.(?:{names})\s*=)', text):
        metadata['脚本契约'] = 'XiugouTV JS 方法'
        return api, encode_json({'js': dict.fromkeys(JS_METHODS, text)}), metadata
    raise ValueError('JS 正文未识别出可调用的 Spider 方法，可提供原订阅或源扩展 ext')


class Companion:
    def __init__(self, folder, site, timeout, *, java=None, jvm_options=(), payloads=(), host_overlay=None):
        self.check_cancel = current_check()
        if self.check_cancel is not None:
            self.check_cancel()
        java = java or XIUGOU / 'jre/bin/java.exe'
        self.jar = XIUGOU / 'dist/companion-service.jar'
        if not java.is_file() or not self.jar.is_file():
            raise ValueError('缺少 XiugouTV Companion，请运行 scripts/install_analyzer_runtime.ps1')
        self.site = site
        self.rpc_id = 0
        self.opener = build_opener(ProxyHandler({}))
        self.log = folder / 'xiugou.log'
        self.digest = sha256_file(self.jar)
        home = folder / 'xiugou-home'
        home.mkdir()
        if payloads:
            cache = home / '.xiugou_tv_companion/jars'
            cache.mkdir(parents=True)
            for payload in payloads:
                shutil.copyfile(payload, cache / payload.name)
        self.stderr = self.log.open('wb')
        flags = ['-Xverify:all', '-Xms16m', '-Xmx768m', '-XX:MaxMetaspaceSize=128m',
                 '-XX:+UseSerialGC', '-Djava.security.manager=allow', f'-Duser.home={home}',
                 f'-Djava.io.tmpdir={folder}', f'-XX:ErrorFile={folder / "hs_err_pid%p.log"}']
        launch = ['-jar', str(self.jar)] if host_overlay is None else [
            '-cp', os.pathsep.join(map(str, (host_overlay, self.jar))), 'com.fongmi.companion.Main'
        ]
        try:
            self.process = subprocess.Popen(
                [str(java), *flags, *jvm_options, *launch, '--port=0', '--stdin-watch=on',
                 f'--parent-pid={os.getpid()}'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=self.stderr, text=True, encoding='utf-8', errors='replace', cwd=folder,
                creationflags=HIDE_CONSOLE,
            )
        except OSError:
            self.stderr.close()
            raise
        self.ready = queue.Queue()
        self.reader = threading.Thread(target=self.read_stdout, daemon=True)
        self.reader.start()
        try:
            port = queue_result(self.ready, timeout, self.check_cancel)
            if not port:
                raise RuntimeError('XiugouTV Companion 未返回监听端口')
            self.url = f'http://127.0.0.1:{port}'
        except queue.Empty:
            self.close()
            raise TimeoutError('等待 XiugouTV Companion 启动超时') from None
        except (RuntimeError, AnalysisCancelled):
            self.close()
            raise

    def observe_stdout(self, line):
        """Optional test observer on the reader thread, before readiness handling."""

    def read_stdout(self):
        for line in self.process.stdout:
            self.observe_stdout(line)
            if match := READY.fullmatch(line.strip()):
                self.ready.put(int(match[1]))
        self.ready.put(None)

    def call(self, method, args, timeout):
        ext, *values = args
        self.rpc_id += 1
        payload = {**self.site, 'ext': ext, 'rpcId': f'analyse-{self.rpc_id}',
                   'timeoutMs': max(1, int(timeout * 1000))}
        if method == '__warm__':
            endpoint = '/spider/load'
            payload['key'] = payload.pop('siteKey')
        else:
            endpoint = '/spider/call'
            payload.update(method=method, **rpc_parameters(method, values))
        result = self.request(endpoint, payload, timeout + 2)
        if result.get('code') != 0:
            stage = result.get('stage') or 'rpc'
            reason = result.get('detail') or result.get('error') or '调用失败'
            return False, f'{stage}: {reason}'
        data = result.get('data', '')
        return True, data if isinstance(data, str) else encode_json(data)

    def request(self, endpoint, payload, timeout):
        with kill_on_cancel(self.process, self.check_cancel):
            return self._request(endpoint, payload, timeout)

    def _request(self, endpoint, payload, timeout):
        req = Request(self.url + endpoint, encode_json(payload).encode(),
                      headers={'Content-Type': 'application/json'})
        limit = 12 * 1024 * 1024
        try:
            with self.opener.open(req, timeout=timeout) as stream:
                raw = stream.read(limit + 1)
        except HTTPError as error:
            with error:
                raw = error.read(limit + 1)
        if len(raw) > limit:
            raise ValueError('XiugouTV Companion 响应超过大小上限')
        try:
            result = json.loads(raw)
            if not isinstance(result, dict):
                raise ValueError('Expected a JSON object')
        except ValueError as error:
            raise ValueError('XiugouTV Companion 返回无效 JSON') from error
        return result

    def close(self):
        if self.process.poll() is None:
            try:
                with kill_on_cancel(self.process, self.check_cancel):
                    if hasattr(self, 'url'):
                        try:
                            self._request('/shutdown', {}, 2)
                        except (OSError, ValueError):
                            pass
                    self.process.stdin.close()
                    self.process.wait(timeout=3)
            except (AnalysisCancelled, OSError, subprocess.TimeoutExpired):
                kill_process(self.process)
        try:
            self.process.stdin.close()
        except OSError:
            pass
        try:
            self.process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            kill_process(self.process)
            self.process.wait()
        self.reader.join(timeout=2)
        self.process.stdout.close()
        self.stderr.close()


def import_cat(location, checksum, timeout):
    with tempfile.TemporaryDirectory(prefix='tvbox-cat-') as work:
        companion = Companion(Path(work), {}, timeout)
        try:
            result = companion.request('/cat/import', {'url': location, 'md5': checksum}, max(timeout, 160))
            if result.get('code') != 0 or not isinstance(result.get('data'), dict):
                raise ValueError(result.get('detail') or result.get('error') or 'CatNode 导入失败')
            return result['data']
        finally:
            companion.close()


def rpc_parameters(method, values):
    if method == 'homeContent':
        return {'filter': 'true'}
    if method == 'categoryContent':
        tid, page, extend = values
        return {'tid': tid, 'pg': page, 'filter': 'true',
                'extend': dict(parse_qsl(extend, keep_blank_values=True))}
    if method == 'searchContent':
        keyword, page = values
        return {'wd': keyword, 'quick': 'false', 'pg': page}
    if method == 'detailContent':
        return {'id': values[0]}
    if method == 'playerContent':
        flag, play_id, _ = values
        return {'flag': flag, 'id': play_id}
    return {}


class HttpType4:
    def __init__(self, api, headers):
        self.api = api
        self.headers = {str(key): str(value) for key, value in headers.items()} if isinstance(headers, dict) else {}

    def call(self, method, args, timeout):
        ext, *values = args
        if method == '__warm__':
            return (True, '') if remote(self.api) else (False, 'HTTP 接口必须使用 HTTP(S)')
        rpc = rpc_parameters(method, values)
        params = {'extend': ext} if ext else {}
        if method == 'homeContent':
            params['filter'] = '1'
        elif method == 'categoryContent':
            extend = encode_json(rpc['extend'])
            params.update(ac='detail', t=rpc['tid'], pg=rpc['pg'], ext=base64.b64encode(extend.encode()).decode())
            if rpc['extend']:
                params['f'] = extend
        elif method == 'searchContent':
            params.update(wd=rpc['wd'], pg=rpc['pg'], quick='0')
        elif method == 'detailContent':
            params.update(ac='detail', ids=rpc['id'])
        elif method == 'playerContent':
            params.update(play=rpc['id'], flag=rpc['flag'])
        parts = urlsplit(self.api)
        query = [(key, value) for key, value in parse_qsl(parts.query, keep_blank_values=True)
                 if key not in params]
        url = urlunsplit(parts._replace(query=urlencode([*query, *params.items()])))
        try:
            _, data, _ = read_input(url, timeout, 8 * 1024 * 1024, headers=self.headers)
            return True, data.decode('utf-8-sig', errors='replace')
        except HTTPError as error:
            error.close()
            return False, f'HTTP {error.code}'
