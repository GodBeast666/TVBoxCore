import gzip
import subprocess
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread

class RedirectHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == '/start':
            self.send_response(302)
            self.send_header('Location', '/final?q=1')
        elif self.path == '/final?q=1':
            self.send_response(200)
            self.send_header('Set-Cookie', 'loopback_fixture=one; Path=/')
        elif self.path == '/catalog/start-relative':
            self.send_response(302)
            self.send_header('Location', '../media/./detail?name=a%2Fb&value=%2E%2E#local')
        elif self.path == '/media/detail?name=a%2Fb&value=%2E%2E':
            self.send_response(200)
        elif self.path == '/start-cookie':
            self.send_response(302)
            self.send_header('Location', '/cookie-check')
            self.send_header('Set-Cookie', 'redirect_fixture=one; Path=/')
        elif self.path == '/cookie-check':
            self.send_response(409 if self.headers.get('Cookie') else 200)
        elif self.path == '/range':
            valid = self.headers.get('Range') == 'bytes=0-0' and 'Accept-Encoding' not in self.headers
            self.send_response(200 if valid else 409)
        elif self.path == '/explicit-cookie-check':
            self.send_response(200 if self.headers.get('Cookie') == 'explicit_fixture=two' else 409)
        else:
            self.send_response(404)
        self.send_header('Content-Length', '0')
        self.end_headers()

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        valid = (
            self.path == '/form?q=%E4%B8%AD%20+%2B'
            and self.headers.get_all('Content-Type') == ['application/x-www-form-urlencoded']
            and self.headers.get_all('Accept-Encoding') == ['gzip']
            and body == b'q=%E4%B8%AD%E6%96%87%20%2B%26*%7E&q=x+y%2B&empty='
        )
        if not valid:
            print(f'Unexpected loopback POST: {self.path!r}, '
                  f'type={self.headers.get_all("Content-Type")!r}, '
                  f'encoding={self.headers.get_all("Accept-Encoding")!r}, body={body!r}', file=sys.stderr)
        data = gzip.compress(b'form-ok') if valid else b''
        self.send_response(200 if valid else 409)
        self.send_header('Set-Cookie', 'form_first=one; Path=/')
        self.send_header('Set-Cookie', 'form_second=two; Path=/')
        self.send_header('Content-Length', str(len(data)))
        if valid:
            self.send_header('Content-Encoding', 'gzip')
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *_args):
        pass

with ThreadingHTTPServer(('127.0.0.1', 0), RedirectHandler) as server:
    worker = Thread(target=server.serve_forever, daemon=True)
    worker.start()
    try:
        result = subprocess.run([str(Path(sys.argv[1]).resolve()),
                                 f'http://127.0.0.1:{server.server_port}'], timeout=10)
    finally:
        server.shutdown()
        worker.join()
raise SystemExit(result.returncode)
