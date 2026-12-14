"""Isolated native worker and MisaTV SpiderHost sessions."""

import base64
import ctypes
import hashlib
import json
import os
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
from pathlib import Path

from source_cancellation import AnalysisCancelled, current_check, kill_on_cancel, kill_process, queue_result, run_command
from source_json import encode_json


HIDE_CONSOLE = subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0
PROJECT_ROOT = Path(__file__).resolve().parents[1]
JVM_COMPANIONS = PROJECT_ROOT / 'analyzer-runtime/jvm-companions'


def binary(value):
    return value.encode('utf-8')


def proxy_failure(error):
    """Preserve only known failure categories. A Spider's error can include private URLs."""
    if error == b'unsupported proxy body: expected ByteArrayInputStream or null':
        return 'Unsupported native proxy response body stream.'
    if error.startswith(b'Spider method not found: '):
        return 'Spider proxy method not found.'
    if error.endswith((b'.proxyInvoke: Spider payload has no ProxyOrigin.proxy(Map)',
                       b'.proxyInvoke: no compatible payload proxy(Map)')):
        return 'Spider proxy payload entry unavailable.'
    if error.startswith(b'proxy response '):
        return 'Invalid Spider proxy response.'
    text = error[:256].decode('utf8', 'replace')
    if '：CPU 时间超过上限（' in text:
        return 'Spider proxy CPU limit exceeded.'
    if '：指令数超过上限，' in text:
        return 'Spider proxy instruction limit exceeded.'
    match = re.match(r'未捕获 Java 异常：Ljava/lang/(UnsatisfiedLinkError|NullPointerException|'
                     r'IllegalArgumentException|NoClassDefFoundError|ExceptionInInitializerError|'
                     r'ClassCastException|ArrayIndexOutOfBoundsException|IllegalStateException);', text)
    if match:
        return 'Spider proxy Java exception: ' + match[1]
    if text.startswith(('未实现的内置方法：', '未找到方法：', 'native method is not implemented: ')):
        return 'Spider proxy method unavailable.'
    if match := re.fullmatch(r'Spider 返回空结果，期间收到 HTTP ([45][0-9]{2})', text):
        return 'Empty Spider proxy response after HTTP ' + match[1]
    return 'Spider proxy call failed.'


class ProxyResponse(ctypes.Structure):
    _fields_ = [('status', ctypes.c_int), ('mime', ctypes.c_char_p), ('headers', ctypes.c_char_p),
                ('body', ctypes.c_void_p), ('size', ctypes.c_size_t)]


DialogCallback = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p,
                                 ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t)


class NativeEngine:
    def __init__(self, dll):
        self.directory = os.add_dll_directory(str(dll.parent)) if os.name == 'nt' else None
        library = ctypes.CDLL(str(dll))
        handle, text, integer = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int

        def bind(name, result, *argtypes):
            fn = getattr(library, 'tvbox_' + name)
            fn.restype, fn.argtypes = result, argtypes
            return fn

        self.destroy = bind('destroy', None, handle)
        self.load = bind('load_config', integer, handle, text)
        self.option = bind('set_option', integer, handle, text, text)
        self.set_cache_dir = (bind('set_cache_dir', integer, handle, text)
                              if hasattr(library, 'tvbox_set_cache_dir') else None)
        self.error = bind('last_error', text, handle)
        self.set_dialog = (bind('set_dialog_handler', integer, handle, DialogCallback, handle)
                           if hasattr(library, 'tvbox_set_dialog_handler') else None)
        self.site_key = b'probe'
        self.dialog_callback = None
        self.cloud = (bind('set_cloud_cookies', integer, handle, text)
                      if hasattr(library, 'tvbox_set_cloud_cookies') else None)
        self.playback_proxy = (bind('playback_proxy', integer, handle, text, text, ctypes.POINTER(ProxyResponse))
                               if hasattr(library, 'tvbox_playback_proxy') else None)
        self.functions = {
            'homeContent': bind('home_content', text, handle, text, integer),
            'homeVideoContent': bind('home_video_content', text, handle, text),
            'categoryContent': bind('category_content', text, handle, text, text, text, integer, text),
            'searchContent': bind('search_content_ex', text, handle, text, text, integer, text),
            'detailContent': bind('detail_content', text, handle, text, text),
            'playerContent': bind('player_content_ex', text, handle, text, text, text, text),
        }
        self.handle = bind('create', handle)()
        if not self.handle:
            raise RuntimeError('tvbox_create 返回空句柄')

    def install_dialog_handler(self, handler):
        if self.set_dialog is None:
            return False

        @DialogCallback
        def callback(_user, _key, spec, _feedback, output, capacity):
            try:
                action = handler(json.loads(spec))
                if action is None:
                    return 0
                data = binary(encode_json(action))
                if len(data) > capacity:
                    return -1
                ctypes.memmove(output, data, len(data))
                return len(data)
            except Exception:
                return -1

        if self.set_dialog(self.handle, callback, None) != 0:
            return False
        self.dialog_callback = callback
        return True

    def call(self, method, args):
        if method == '__warm__':
            config, log, timeout, cache, *options = args
            extras = options[2] if len(options) > 2 else {}
            if cookies := extras.get('cloud_cookies'):
                if self.cloud is None:
                    return False, '当前 DLL 不支持网盘 Cookie 复用，请在高级参数选择新版 DLL。'
                if self.cloud(self.handle, binary(encode_json(cookies))) != 0:
                    return False, 'DLL 拒绝网盘 Cookie，或当前 DLL 未使用 WinHTTP。'
            if seed := extras.get('private_preference'):
                if self.option(self.handle, b'android.private_preference', binary(encode_json(seed))) != 0:
                    return False, 'DLL 未能装入频道授权的登录配置。'
            for key, value in [('log_file', log), ('log_level', options[0] if options else 'debug'),
                               ('android.package_name', extras.get('android_package_name')),
                               ('normalize_catalog_json', extras.get('normalize_catalog_json')),
                               ('public_playback_fallback', extras.get('public_playback_fallback')),
                               ('same_file_preview', extras.get('same_file_preview')),
                               ('media_proxy_port', extras.get('media_proxy_port')),
                               ('timeout_ms', str(timeout)),
                               ('result_cache_ttl_ms', options[1] if len(options) > 1 else None),
                               ('local_proxy_host', '127.0.0.1' if extras.get('proxy_port') else None),
                               ('local_proxy_port', str(extras['proxy_port']) if extras.get('proxy_port') else None),
                               ('local_proxy_probe_port', str(extras['proxy_probe_port'])
                                if extras.get('proxy_probe_port') else None),
                               ('local_proxy_probe_ports', ','.join(map(str, extras['proxy_probe_ports']))
                                if extras.get('proxy_probe_ports') else None)]:
                if value is not None and self.option(self.handle, binary(key), binary(value)) != 0:
                    return False, (self.error(self.handle) or b'').decode('utf-8', errors='replace')
            if cache is not None:
                path = binary(cache)
                # Older comparison DLLs expose the same setting through tvbox_set_option.
                status = (self.set_cache_dir(self.handle, path) if self.set_cache_dir
                          else self.option(self.handle, b'cache_dir', path))
                if status != 0:
                    return False, (self.error(self.handle) or b'').decode('utf-8', errors='replace')
            ok = self.load(self.handle, binary(encode_json(config))) == 0
            if ok:
                sites = config.get('sites', [])
                self.site_key = binary(str(sites[0].get('key') or 'probe')) if len(sites) == 1 else b'probe'
            out = b'' if ok else self.error(self.handle)
        elif method == '__playback_proxy__':
            if self.playback_proxy is None:
                return False, '当前 DLL 不支持 Spider 播放代理。'
            response = ProxyResponse()
            status = self.playback_proxy(self.handle, self.site_key, binary(encode_json(args[0])), ctypes.byref(response))
            if status != 0:
                return False, proxy_failure(self.error(self.handle) or b'')
            if response.status == 0:
                return False, 'Spider proxy returned null.'
            if response.status < 100 or response.size > 64 * 1024 * 1024:
                return False, 'Spider proxy returned an invalid status or exceeded the 64 MiB response limit.'
            body = ctypes.string_at(response.body, response.size) if response.size else b''
            return True, dict(status=response.status, mime=(response.mime or b'').decode('utf-8', 'replace'),
                              headers=json.loads(response.headers or b'{}'), body=base64.b64encode(body).decode())
        else:
            out = self.functions[method](self.handle, self.site_key, *[
                binary(arg) if isinstance(arg, str) else arg for arg in args
            ])
            ok = out is not None
            if not ok:
                out = self.error(self.handle)
        return ok, (out or b'').decode('utf-8', errors='replace')

    def close(self):
        self.destroy(self.handle)
        if self.directory is not None:
            self.directory.close()


def native_worker(dll):
    engine = NativeEngine(dll)
    active = None
    dialog_lock = threading.Lock()

    def dialog(spec):
        with dialog_lock:
            if active is None or not isinstance(spec, dict):
                return None
            if spec.get('androidChoice') is not True and spec.get('androidImage') is not True:
                return None
            print(encode_json(dict(id=active, dialog=spec)), flush=True)
            reply = json.loads(sys.stdin.readline())
            if not isinstance(reply, dict) or reply.get('dialog_reply') != active:
                raise ValueError('invalid native dialog reply')
            return reply.get('action')

    try:
        for line in sys.stdin:
            if line.strip() == 'quit':
                break
            req = json.loads(line)
            interactive = req.get('interactive') is True and req['method'] == 'playerContent'
            if interactive and engine.dialog_callback is None:
                engine.install_dialog_handler(dialog)
            if interactive and engine.dialog_callback is not None:
                active = req['id']
            ok, data = (True, '') if req['method'] == '__ready__' else engine.call(req['method'], req['args'])
            with dialog_lock:
                active = None
                print(encode_json(dict(id=req['id'], ok=ok, data=data)), flush=True)
    finally:
        engine.close()


class Session:
    def __init__(self, command, stderr, class_name='', cwd=None, *, dialog_handler=None, check_cancel=None,
                 env_overrides=None):
        self.check_cancel = check_cancel or current_check()
        if self.check_cancel is not None:
            self.check_cancel()
        self.stderr = stderr.open('wb')
        try:
            self.process = subprocess.Popen(
                [str(element) for element in command], stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=self.stderr, text=True, encoding='utf-8',
                errors='replace', cwd=cwd, creationflags=HIDE_CONSOLE,
                env={**os.environ, **(env_overrides or {}), 'PYTHONIOENCODING': 'utf-8'},
            )
        except OSError:
            self.stderr.close()
            raise
        self.class_name = class_name
        self.dialog_handler = dialog_handler
        self.replies = queue.Queue()
        self.counter = 0
        self.reader = threading.Thread(target=self.read_stdout, daemon=True)
        self.reader.start()

    def read_stdout(self):
        for line in self.process.stdout:
            try:
                response = json.loads(line)
            except ValueError:
                continue
            if isinstance(response, dict) and 'id' in response:
                self.replies.put(response)
        self.replies.put(None)

    def call(self, method, args, timeout):
        with kill_on_cancel(self.process, self.check_cancel):
            return self._call(method, args, timeout)

    def _call(self, method, args, timeout):
        self.counter += 1
        request = dict(id=str(self.counter), className=self.class_name, method=method, args=args)
        if self.dialog_handler is not None and method == 'playerContent':
            request['interactive'] = True
        self.process.stdin.write(encode_json(request) + '\n')
        self.process.stdin.flush()
        deadline = time.monotonic() + timeout
        dialog_count = 0
        while True:
            try:
                remaining = max(0, deadline - time.monotonic())
                reply = queue_result(self.replies, remaining, self.check_cancel)
            except queue.Empty:
                kill_process(self.process)
                raise TimeoutError(f'{method} 超过 {timeout:g} 秒') from None
            if reply is None:
                raise RuntimeError(f'执行进程退出，退出码 {self.process.wait(timeout=1)}')
            if reply['id'] != request['id']:
                raise RuntimeError('执行进程返回了不匹配的请求编号')
            if 'dialog' not in reply:
                return reply.get('ok') is True, reply.get('data', '')
            dialog_count += 1
            before = time.monotonic()
            try:
                if not request.get('interactive') or dialog_count > 8:
                    raise RuntimeError('当前调用不支持继续显示频道对话框')
                action = self.dialog_handler(reply['dialog'])
                answer = dict(dialog_reply=request['id'], action=action)
                self.process.stdin.write(encode_json(answer) + '\n')
                self.process.stdin.flush()
            except BaseException:
                kill_process(self.process)
                raise
            deadline += time.monotonic() - before
            if reply['dialog'].get('androidImage') is True:
                # The Spider owns the scan and playback timers; leave room for both.
                deadline = max(deadline, time.monotonic() + 75)

    def close(self):
        if self.process.poll() is None:
            try:
                with kill_on_cancel(self.process, self.check_cancel):
                    self.process.stdin.write('quit\n')
                    self.process.stdin.flush()
                    self.process.wait(timeout=2)
            except (AnalysisCancelled, OSError, subprocess.TimeoutExpired):
                kill_process(self.process)
                self.process.wait()
        self.reader.join(timeout=1)
        self.process.stdout.close()
        try:
            self.process.stdin.close()
        except OSError:
            pass
        self.stderr.close()


def run_jar_tool(command, folder, log_name, timeout):
    with (folder / log_name).open('wb') as log:
        return run_command([str(item) for item in command], cwd=folder, timeout=timeout,
                           stdout=log, stderr=subprocess.STDOUT, creationflags=HIDE_CONSOLE)


def prepare_jvm_jar(source, target, java, tools, bridge, folder, timeout):
    settings = ['-Xmx384m', '-XX:+UseSerialGC', '-Dfile.encoding=UTF-8']
    # Keep the output in a ZIP throughout. Writing classes to a Windows directory
    # loses distinct DEX packages whose names differ only by case.
    converter = java
    if configured := os.environ.get('TVBOX_D2J_JAVA'):
        converter = Path(configured)
        if not converter.is_absolute() or not converter.is_file():
            raise ValueError('TVBOX_D2J_JAVA 需要指向可用 Java 程序的绝对路径')
    log = target.stem + '-conversion.log'
    with tempfile.TemporaryDirectory(dir=folder) as scratch:
        generated = Path(scratch).resolve() / 'classes.jar'
        result = run_jar_tool([converter, *settings, '-cp', tools,
                               'com.googlecode.dex2jar.tools.Dex2jarCmd', source, '-o', generated],
                              folder, log, timeout)
        # dex2jar can exit with 0 after ZipFS rejects writes, leaving an empty or partial ZIP.
        with (folder / log).open('rb') as diagnostics:
            if b'java.nio.file.ReadOnlyFileSystemException' in diagnostics.read(65536):
                raise ValueError('dex2jar 写入 JAR 失败（ZipFS 只读），可通过 TVBOX_D2J_JAVA 指定兼容的转换工具运行时')
        classes = {name for name in jar_entries(generated) if name.endswith('.class')}
        if result.returncode or not classes:
            raise ValueError(f'dex2jar 转换失败，退出码 {result.returncode}，请检查转换日志与类文件输出')
        generated.replace(target)
    if bridge.is_file():
        repaired = target.with_suffix('.repaired.jar')
        shutil.copyfile(target, repaired)
        try:
            result = run_jar_tool([java, *settings, '-cp', os.pathsep.join((str(bridge), tools)),
                                   'com.winbox.nativebridge.DexJarRepair', source, repaired, java, tools],
                                  folder, target.stem + '-repair.log', timeout)
            if result.returncode == 0 and classes.issubset(jar_entries(repaired)):
                repaired.replace(target)
        except subprocess.TimeoutExpired:
            pass
    if zipfile.is_zipfile(source):
        with zipfile.ZipFile(source) as raw, zipfile.ZipFile(target, 'a', zipfile.ZIP_DEFLATED) as output:
            names = set(output.namelist())
            for entry in raw.infolist():
                name = entry.filename
                resource = name.startswith('assets/') or name.lower().endswith(('.so', '.guard'))
                if resource and name not in names and not entry.is_dir():
                    with raw.open(entry) as reader, output.open(name, 'w') as writer:
                        shutil.copyfileobj(reader, writer)
                    names.add(name)
    return target


def jar_entries(path):
    try:
        with zipfile.ZipFile(path) as jar:
            return set(jar.namelist())
    except (OSError, zipfile.BadZipFile):
        return set()


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(block)
    return digest.hexdigest()


def find_jvm_companion(cache, source, class_name):
    base = class_name.removesuffix('Guard').removesuffix('Amns').replace('.', '/')
    wanted = {base + '.class', base + 'Origin.class'}
    digest = sha256_file(source)
    size = source.stat().st_size
    for raw in sorted((cache / 'jars').glob('*.jar')):
        try:
            if raw.stat().st_size != size or sha256_file(raw) != digest:
                continue
        except OSError:
            continue
        payloads = cache / 'payloads' / raw.stem
        try:
            index = json.loads((payloads / 'index.json').read_text(encoding='utf-8-sig'))
        except (OSError, ValueError):
            index = {}
        preferred = index.get(class_name) if isinstance(index, dict) else None
        candidates = sorted(payloads.glob('*.r2.jar'))
        candidates.sort(key=lambda path: path.name != preferred)
        for candidate in candidates:
            if wanted & jar_entries(candidate):
                return candidate
    for directory in (source.parent / 'payload-dex', cache / 'jars/payload-dex', JVM_COMPANIONS,
                      PROJECT_ROOT / 'build/source-analysis/jvm-companions'):
        candidate = directory / f'{digest}.jar'
        if jar_entries(candidate):
            return candidate
    return None


class CompanionUnavailable(ValueError):
    pass


def start_jvm(runtime, source, override, class_name, folder, timeout, *, companion_override=None, jvm_options=()):
    java = runtime / 'jre/bin/java.exe'
    shims = runtime / 'shims'
    base_shims = [shims / name for name in ('go-proxy-shim.jar', 'spider-host.jar', 'prefs-shim.jar',
                                           'stubs.jar', 'okhttp4-compat.jar')]
    libs = sorted((runtime / 'libs').glob('*.jar'))
    if not java.is_file() or not libs or not (runtime / 'shims/spider-host.jar').is_file():
        raise ValueError('JVM 目录缺少 jre/bin/java.exe、libs 或 shims/spider-host.jar')
    raw_entries = jar_entries(source)
    tools = os.pathsep.join(map(str, sorted((runtime / 'd2j').glob('*.jar'))))
    cache = runtime.parents[1] / 'jvm_cache'
    guarded = class_name.endswith(('Guard', 'Amns')) and any(
        name.lower().endswith(('.so', '.guard')) for name in raw_entries)
    companion = None
    if companion_override:
        companion = Path(companion_override).resolve(strict=True)
    elif guarded:
        companion = find_jvm_companion(cache, source, class_name)
        if companion is None:
            raise CompanionUnavailable('缺少与当前 JAR 和入口类匹配的 MisaTV 配套实现')
    if override:
        jvm_jar = Path(override).resolve(strict=True)
    else:
        if not tools:
            raise ValueError('JVM 目录缺少 dex2jar 工具')
        jvm_jar = prepare_jvm_jar(source, folder / 'converted.jar', java, tools,
                                  shims / 'native-bridge.jar', folder, timeout)
    companion_input = companion
    if companion:
        entries = jar_entries(companion)
        if 'classes.dex' in entries and not any(name.endswith('.class') for name in entries):
            if not tools:
                raise ValueError('缺少 dex2jar 工具，无法转换 JVM 配套 DEX')
            companion = prepare_jvm_jar(companion, folder / 'companion.jar', java, tools,
                                        shims / 'native-bridge.jar', folder, timeout)
        if not any(name.endswith('.class') for name in jar_entries(companion)):
            raise ValueError('JVM 配套 JAR 未包含 Java 类')
    flags = ['-Djava.security.manager=allow', '-Dfile.encoding=UTF-8',
             '-Dsun.stdout.encoding=UTF-8', '-Dsun.stderr.encoding=UTF-8', '-Dtvbox.proxy.port=0',
             f'-Djava.io.tmpdir={folder}', f'-Dtvbox.spiderCacheDir={folder / "spider-cache"}']
    packages = ('java.lang', 'java.lang.reflect', 'java.lang.invoke', 'java.util',
                'java.util.concurrent', 'java.io', 'java.net', 'java.nio', 'java.security',
                'java.text', 'sun.net.www.protocol.jar')
    flags += [f'--add-opens=java.base/{package}=ALL-UNNAMED' for package in packages]
    if guarded or companion:
        base_shims.insert(0, shims / 'shell-shim.jar')
    if companion:
        # MisaTV uses this JVM option for its converted compatibility archives.
        flags.append('-noverify')
        spec = [companion]
        entries = jar_entries(companion)
        if ('com/github/catvod/spider/ProxyOrigin.class' in entries and
                'com/github/catvod/spider/Proxy.class' not in entries and
                (shims / 'proxy-bridge.jar').is_file()):
            spec.insert(0, shims / 'proxy-bridge.jar')
        flags.append('-Dtvbox.shellShimClasses=' + os.pathsep.join(map(str, spec)))
    classpath = [path for path in base_shims if path.is_file()] + libs
    if guarded and not any('android/content/ContextWrapper.class' in jar_entries(path)
                           for path in classpath):
        javac = java.with_name('javac.exe')
        if not javac.is_file():
            raise ValueError('JVM 缺少 android.content.ContextWrapper，且未提供 javac 编译兼容类')
        support = folder / 'jvm-support'
        support.mkdir()
        source_file = Path(__file__).resolve().parent / 'jvm_shims/android/content/ContextWrapper.java'
        result = run_jar_tool([javac, '--release', '8', '-cp', shims / 'stubs.jar',
                               '-d', support, source_file], folder, 'support.log', timeout)
        if result.returncode:
            raise ValueError(f'编译 JVM Android 兼容类失败，退出码 {result.returncode}')
        classpath.append(support)
    command = [java, *flags, *jvm_options, '-cp', os.pathsep.join(map(str, classpath)),
               'SpiderHost', '--serve', jvm_jar]
    session = Session(command, folder / 'jvm.log', class_name, folder)
    session.jar = jvm_jar
    session.companion = companion_input
    return session


if __name__ == '__main__':
    native_worker(Path(sys.argv[1]))

