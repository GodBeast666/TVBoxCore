"""Verify that native Java workers overlap URL.openStream against a loopback server.

The Java executable is used only to assemble the local DEX fixture; the DLL runs it.
"""
import argparse
import ctypes
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import subprocess
import tempfile
from threading import Barrier, BrokenBarrierError, Thread
from time import perf_counter, sleep
from zipfile import ZipFile


def probe(dll, jar, cache, port, *, spider='WorkerUrlSpider', suffix=''):
    library = ctypes.CDLL(str(dll))
    ptr, text, integer = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int

    def bind(name, result, *args):
        fn = getattr(library, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, args
        return fn

    create = bind('create', ptr)
    destroy = bind('destroy', None, ptr)
    option = bind('set_option', integer, ptr, text, text)
    load = bind('load_config', integer, ptr, text)
    home = bind('home_content', text, ptr, text, integer)
    error = bind('last_error', text, ptr)
    context = create()
    if not context:
        raise RuntimeError('tvbox_create failed')
    try:
        for key, value in {'cache_dir': str(cache), 'local_proxy_host': '127.0.0.1',
                           'local_proxy_port': str(port), 'log_level': 'debug',
                           'log_file': str(cache.parent / 'native.log')}.items():
            if option(context, key.encode('ascii'), value.encode('utf-8')):
                raise RuntimeError(error(context))
        url = f'http://127.0.0.1:{port}{suffix}'
        config = {'spider': str(jar), 'sites': [
            {'key': 'fixture', 'type': 3, 'api': 'csp_' + spider, 'ext': url}]}
        started = perf_counter()
        if load(context, json.dumps(config).encode('utf-8')):
            raise RuntimeError(error(context))
        raw = home(context, b'fixture', 0)
        if raw is None:
            raise RuntimeError(error(context))
        return json.loads(raw), round((perf_counter() - started) * 1000, 1)
    finally:
        option(context, b'log_file', b'')
        destroy(context)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('runtime', type=Path)
    cli.add_argument('dll', type=Path)
    cli.add_argument('--expect-serialized', action='store_true', help='optional comparison with a pre-fix DLL')
    cli.add_argument('--slow-init', action='store_true', help='stream both startup bodies past the ordinary worker deadline')
    args = cli.parse_args()
    fixtures = Path(__file__).resolve().parent / 'fixtures'
    rendezvous = Barrier(2)
    served = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            try:
                rendezvous.wait(timeout=0.35)
                status, body = 200, b'A'
            except BrokenBarrierError:
                status, body = 503, b''
            served.append((self.path, status))
            self.send_response(status)
            if args.slow_init and status == 200:
                self.send_header('Content-Length', '60')
                self.end_headers()
                for _ in range(60):
                    self.wfile.write(body)
                    self.wfile.flush()
                    sleep(0.1)
            else:
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

    with tempfile.TemporaryDirectory(prefix='tvbox-worker-url-') as temp:
        folder = Path(temp)
        dex, jar = folder / 'classes.dex', folder / 'workers.jar'
        runtime = args.runtime.resolve(strict=True)
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixtures / 'WorkerUrlSpider.smali'],
                       check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                result, ms = probe(args.dll.resolve(strict=True), jar, folder / 'cache',
                                   server.server_port)
                print(json.dumps({'result': result, 'elapsed_ms': ms, 'served': sorted(served)}))
                if args.slow_init and 'draining Spider init downloads:' not in (
                        folder / 'native.log').read_text(encoding='utf-8', errors='replace'):
                    raise AssertionError('startup downloads did not exercise the progress grace')
                expected = 503 if args.expect_serialized else 200
                if (result.get('complete') is not (not args.expect_serialized) or
                        sorted(served) != [('/first', expected), ('/second', expected)]):
                    print((folder / 'native.log').read_text(encoding='utf-8', errors='replace'))
                    raise SystemExit('URL workers did not match the expected execution mode')
            finally:
                server.shutdown()
                thread.join()


if __name__ == '__main__':
    main()


