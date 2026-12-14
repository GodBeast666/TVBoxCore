#!/usr/bin/env python3
"""Local HTTP server that returns a `Content-Encoding: gzip` body (B1 acceptance).

Starts a loopback HTTP/1.1 server on 127.0.0.1:<port>, serves:
  GET /gzip     -> 200, `Content-Encoding: gzip`, body = gzip(JSON payload)
  GET /identity -> 200, plain body
  GET /redirect -> 302 to /gzip (intermediate hop also sends Set-Cookie)
  GET /hop      -> 302 -> /gzip with `Set-Cookie: challenge=1` on the 302
The server writes its port to the given file (or stdout as `port=<n>`), serves until
it receives a line on stdin / file `--stop-file` appears, and exits.

Usage:
  python tests/local_gzip_server.py --port 0 --port-file <file> [--serve-seconds 60]
"""
from __future__ import annotations

import argparse
import gzip
import json
import socket
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

PAYLOAD = json.dumps({
    "name": "tvbox-gzip-probe",
    "items": [{"k": i, "v": "值" * 8} for i in range(64)],
}, ensure_ascii=False).encode("utf-8")


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):  # keep the console quiet
        pass

    def _send(self, status: int, body: bytes, headers: list[tuple[str, str]]):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self):  # noqa: N802 - required by BaseHTTPRequestHandler
        path = self.path.split("?", 1)[0]
        if path == "/gzip":
            self._send(200, gzip.compress(PAYLOAD), [
                ("Content-Type", "application/json; charset=utf-8"),
                ("Content-Encoding", "gzip"),
                ("Vary", "Accept-Encoding"),
            ])
        elif path == "/identity":
            self._send(200, PAYLOAD, [("Content-Type", "application/json; charset=utf-8")])
        elif path == "/hop":
            # Intermediate hop: 302 + Set-Cookie, then the browser/UA must replay the cookie.
            self._send(302, b"", [
                ("Location", "/cookie-check"),
                ("Set-Cookie", "challenge=1; Path=/"),
            ])
        elif path == "/cookie-check":
            cookie = self.headers.get("Cookie") or ""
            ok = "challenge=1" in cookie
            self._send(200 if ok else 403,
                       b'{"cookie_ok":' + (b"true" if ok else b"false") + b"}",
                       [("Content-Type", "application/json")])
        elif path == "/hop-gzip":
            # 302 (Set-Cookie) -> /gzip: intermediate hop cookie + gzip final body.
            self._send(302, b"", [
                ("Location", "/gzip"),
                ("Set-Cookie", "hop_cookie=1; Path=/"),
            ])
        else:
            self._send(404, b"not found", [("Content-Type", "text/plain")])


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=0)
    parser.add_argument("--port-file", default="")
    parser.add_argument("--serve-seconds", type=float, default=90.0)
    args = parser.parse_args()

    httpd = HTTPServer(("127.0.0.1", args.port), Handler)
    httpd.daemon_threads = True
    port = httpd.server_address[1]
    if args.port_file:
        Path(args.port_file).write_text(str(port), encoding="utf-8")
    print(f"port={port}", flush=True)
    print(f"payload_bytes={len(PAYLOAD)} gzip_bytes={len(gzip.compress(PAYLOAD))}", flush=True)

    def stop_later():
        time.sleep(args.serve_seconds)
        httpd.shutdown()

    threading.Thread(target=stop_later, daemon=True).start()
    try:
        httpd.serve_forever(poll_interval=0.1)
    except KeyboardInterrupt:
        pass
    httpd.server_close()
    print("server stopped", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
