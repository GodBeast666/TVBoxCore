"""Verify default and explicit OkHttp User-Agent values on the wire."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import subprocess
import tempfile
from threading import Thread
from unittest.mock import patch
from zipfile import ZipFile

from probe_worker_url_parallel import probe


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        body = json.dumps(self.headers.get_all('User-Agent')).encode()
        status = 200
        if self.path == '/transient':
            self.server.requests += 1
            status = 502 if self.server.requests == 1 else 200
            body = json.dumps([status]).encode()
        self.send_response(status)
        self.send_header('X-Fixture', 'one')
        self.send_header('X-Fixture', 'two')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    fixture = Path(__file__).with_name('fixtures') / 'OkHttpAgentSpider.smali'
    with tempfile.TemporaryDirectory() as work, ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        folder = Path(work)
        jar, dex = folder / 'fixture.jar', folder / 'classes.dex'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            for path, expected in (('default', 'okhttp/3.12.1'), ('explicit', 'fixture-explicit-agent'),
                                   ('response', True)):
                actual, _ = probe(args.dll.resolve(strict=True), jar, folder / path, server.server_port,
                                  spider='OkHttpAgentSpider', suffix='/' + path)
                assert actual == [expected], (path, actual)
                print(f'{path}: {actual[0]}')
            for mode, expected in (('0', (200, 2)), ('1', (502, 1))):
                server.requests = 0
                with patch.dict(os.environ, TVBOX_HTTP_ORIGINAL_RESPONSE=mode):
                    actual, _ = probe(args.dll.resolve(strict=True), jar, folder / ('transient-' + mode),
                                      server.server_port, spider='OkHttpAgentSpider', suffix='/transient')
                observed = (actual[0], server.requests)
                print(f'original_response={mode} body_status={actual[0]} requests={server.requests}')
                assert observed == expected, (mode, observed, expected)
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
