"""Run the native URLConnection DEX fixture against an HTTP loopback server."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import subprocess
import tempfile
from threading import Thread
from zipfile import ZipFile

from probe_worker_url_parallel import probe


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('runtime', type=Path)
    cli.add_argument('dll', type=Path)
    opts = cli.parse_args()
    runtime = opts.runtime.resolve(strict=True)
    fixture = Path(__file__).with_name('fixtures') / 'UrlConnectionSpider.smali'
    received = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = self.rfile.read(int(self.headers['Content-Length']))
            received.append((self.headers.get('X-Fixture'), self.headers.get('Content-Type'), body))
            response = b'{"ok":true}'
            self.send_response(200)
            self.send_header('Content-Length', str(len(response)))
            self.end_headers()
            self.wfile.write(response)

    with tempfile.TemporaryDirectory(prefix='tvbox-url-connection-') as name, \
            ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        folder = Path(name)
        dex, jar = folder / 'classes.dex', folder / 'fixture.jar'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        worker = Thread(target=server.serve_forever, daemon=True)
        worker.start()
        try:
            try:
                data, _ = probe(opts.dll.resolve(strict=True), jar, folder / 'cache', server.server_port,
                                spider='UrlConnectionSpider')
            except RuntimeError as error:
                raise AssertionError((received, (folder / 'native.log').read_text(encoding='utf-8'))) from error
            if data != {'ok': True} or received != [('native', 'application/x-www-form-urlencoded', b'A\0\xff')]:
                raise AssertionError((data, received))
            print('URLConnection: headers, binary POST, one request and response stream passed')
        finally:
            server.shutdown()
            worker.join()


if __name__ == '__main__':
    main()
