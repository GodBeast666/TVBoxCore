"""Exercise request and response mutation through the native OkHttp interceptor chain."""

import argparse
import ctypes
import json
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        body = f"{self.headers.get('X-First')}|{self.headers.get('X-Second')}".encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/plain; charset=utf-8')
        self.send_header('X-Backend', 'ok')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args):
        pass


def run(command):
    result = subprocess.run(command, capture_output=True, text=True, encoding='utf-8', timeout=30)
    if result.returncode:
        raise RuntimeError(f"Command failed ({result.returncode}): {command}\n"
                           f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def build_fixture(runtime, folder):
    java = runtime / 'jre/bin/java.exe'
    javac = runtime / 'jre/bin/javac.exe'
    jar_tool = runtime / 'jre/bin/jar.exe'
    classes = folder / 'classes'
    classes.mkdir(parents=True, exist_ok=True)
    libs = runtime / 'libs'
    classpath = ';'.join(str(path) for path in (
        runtime / 'shims/stubs.jar', libs / 'okhttp-3.14.9.jar', libs / 'okio-1.17.5.jar'))
    source = Path(__file__).with_name('fixtures') / 'InterceptorProbeSpider.java'
    run([javac, '--release', '8', '-cp', classpath, '-d', classes, source])

    dex = folder / 'classes.dex'
    run([java, '-cp', runtime / 'd2j/dx-30.0.2.jar', 'com.android.dx.command.Main',
         '--dex', f'--output={dex}', classes])
    fixture = folder / 'interceptor-probe.jar'
    run([jar_tool, 'cf', fixture, '-C', folder, 'classes.dex'])
    return fixture


def run_native(dll_path, fixture, endpoint):
    dll = ctypes.CDLL(str(dll_path))
    handle, text, integer = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int

    def bind(name, result, *params):
        function = getattr(dll, 'tvbox_' + name)
        function.restype = result
        function.argtypes = params
        return function

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    load = bind('load_config', integer, handle, text)
    home = bind('home_content', text, handle, text, integer)
    last_error = bind('last_error', text, handle)
    engine = create()
    if not engine:
        raise RuntimeError('tvbox_create failed')
    try:
        config = {
            'spider': str(fixture),
            'sites': [{'key': 'interceptor-probe', 'type': 3,
                       'api': 'csp_InterceptorProbeSpider', 'ext': endpoint}],
        }
        if load(engine, json.dumps(config).encode('utf-8')) != 0:
            raise RuntimeError(last_error(engine).decode('utf-8', errors='replace'))
        result = home(engine, b'interceptor-probe', 1)
        if result is None:
            raise RuntimeError(last_error(engine).decode('utf-8', errors='replace'))
        return result.decode('utf-8')
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--runtime', type=Path, required=True)
    parser.add_argument('--dll', type=Path, required=True)
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    dll = args.dll.resolve(strict=True)
    if args.out:
        folder = args.out.resolve()
        folder.mkdir(parents=True, exist_ok=True)
        fixture = build_fixture(runtime, folder)
        actual = run_server(dll, fixture)
    else:
        with tempfile.TemporaryDirectory(prefix='tvbox-interceptor-') as directory:
            fixture = build_fixture(runtime, Path(directory))
            actual = run_server(dll, fixture)
    expected = 'one|two|first|ok'
    if actual != expected:
        raise RuntimeError(f'Interceptor response mismatch. Expected {expected!r}, received {actual!r}')
    print(f'Native OkHttp interceptor regression passed: {actual}')


def run_server(dll, fixture):
    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            endpoint = f'http://127.0.0.1:{server.server_port}/interceptor'
            return run_native(dll, fixture, endpoint)
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
