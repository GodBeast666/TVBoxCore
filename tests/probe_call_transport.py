"""Exercise actual DLL errors: transport context must not alter Spider return semantics."""
import argparse
from contextlib import closing
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import socket
import subprocess
import tempfile
from threading import Thread
from time import perf_counter, sleep
from zipfile import ZipFile

from source_probe_runtime import NativeEngine


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        self.server.hits += 1
        if not self.server.respond:
            self.connection.shutdown(socket.SHUT_RDWR)
            self.close_connection = True
            return
        sleep(0.7)  # The local connect budget must not bound a live server's response.
        self.send_response(200)
        self.send_header('Content-Length', '1')
        self.end_headers()
        self.wfile.write(b'A')


def probe(dll, jar, work, server):
    server.respond, server.hits = False, 0
    port = server.server_port
    endpoint = f'http://127.0.0.1:{port}/PRIVATE_PATH?token=PRIVATE_QUERY'
    config = {'spider': str(jar), 'sites': [dict(type=3, api='csp_CallTransportSpider',
                                               key='call', name='call', ext=endpoint)]}
    with closing(NativeEngine(dll)) as engine:
        ok, error = engine.call('__warm__', [config, None, 4000, str(work / 'cache'),
                                             'error', None, {'proxy_port': port}])
        if not ok:
            raise AssertionError(error)
        for flag in ('direct', 'thread', 'pool', 'detail'):
            hits = server.hits
            if flag == 'detail':
                ok, error = engine.call('detailContent', ['id'])
                expected = 'IOException'
            else:
                ok, error = engine.call('playerContent', [flag, 'id', ''])
                expected = 'playerContent 返回空'
            if server.hits <= hits or ok or expected not in error or 'phase=' not in error:
                raise AssertionError((flag, server.hits, ok, error.split('http://')[0]))
            if 'PRIVATE_' in error or f'127.0.0.1:{port}' not in error:
                raise AssertionError('diagnostic redaction or port mismatch')
            ok, error = engine.call('playerContent', ['clean', 'id', ''])
            if ok or error != 'playerContent 返回空':
                raise AssertionError('transport hint leaked to the next empty call')
            print(flag, 'context present, redacted and scoped')
        if engine.call('playerContent', ['success', 'id', '']) != (True, '{"list":[]}'):
            raise AssertionError('valid business result replaced with transport failure')
        if engine.error(engine.handle):
            raise AssertionError('stale last_error after successful call')
        server.respond = True
        if engine.call('detailContent', ['id']) != (True, ''):
            raise AssertionError('valid empty detail changed to NULL')
        print('successful response and empty detail preserved')


def check_closed_port(dll, jar, work):
    # Bind without listening so an unrelated process cannot claim the port.
    with socket.socket() as reserved, closing(NativeEngine(dll)) as engine:
        reserved.bind(('127.0.0.1', 0))
        endpoint = f'http://127.0.0.1:{reserved.getsockname()[1]}/absent'
        config = {'spider': str(jar), 'sites': [dict(type=3, api='csp_CallTransportSpider',
                                                   key='absent', name='absent', ext=endpoint)]}
        ok, error = engine.call('__warm__', [config, None, 4000, str(work / 'empty-cache'), 'error'])
        if not ok:
            raise AssertionError(error)
        started = perf_counter()
        ok, error = engine.call('playerContent', ['direct', 'id', ''])
        elapsed = perf_counter() - started
        print(f'closed loopback elapsed_ms={elapsed * 1000:.1f}')
        if ok or 'phase=' not in error or elapsed > 1.5:
            raise AssertionError('closed loopback did not fail within its connection budget')


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('runtime', type=Path)
    cli.add_argument('dll', type=Path)
    args = cli.parse_args()
    runtime, dll = args.runtime.resolve(strict=True), args.dll.resolve(strict=True)
    fixture = Path(__file__).resolve().parent / 'fixtures/CallTransportSpider.smali'
    with tempfile.TemporaryDirectory(dir=dll.parent.parent) as temp, ThreadingHTTPServer(('127.0.0.1', 0), Fixture) as server:
        work = Path(temp)
        dex, jar = work / 'classes.dex', work / 'fixture.jar'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        if not dex.is_file():
            raise RuntimeError('smali assembly did not produce classes.dex')
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            probe(dll, jar, work, server)
            check_closed_port(dll, jar, work)
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
