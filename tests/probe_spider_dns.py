"""Exercise Spider DNS overrides through the Windows native HTTP backend."""

import argparse
import ctypes
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        self.server.hits.append((self.headers["Host"], self.path))
        self.server.cookies.append(self.headers.get("Cookie"))
        redirects = {
            "/same": "/plain",
            "/cross": f"http://next.redirect.invalid:{self.server.server_port}/plain",
            "/unmapped": f"http://unmapped.invalid:{self.server.server_port}/plain",
            "/jar-cross": f"http://next.jar.invalid:{self.server.server_port}/plain",
        }
        if self.path in redirects:
            self.send_response(302)
            self.send_header("Location", redirects[self.path])
            if self.path in ("/same", "/cross"):
                self.send_header("Set-Cookie", "fixture=redirect; Path=/")
            body = b""
        elif self.path == "/retry-502" and len(self.server.hits) == 1:
            self.send_response(502)
            body = b"Temporary gateway failure"
        else:
            self.send_response(200)
            body = self.headers["Host"].encode()
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_args):
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path)
    parser.add_argument("jar", type=Path)
    parser.add_argument("--log", type=Path)
    parser.add_argument("--doh-url", help="Optionally test an HTTPS DoH endpoint using example.com")
    args = parser.parse_args()
    library = ctypes.CDLL(str(args.dll.resolve(strict=True)))
    pointer, text = ctypes.c_void_p, ctypes.c_char_p

    def bind(name, result, *parameters):
        fn = getattr(library, "tvbox_" + name)
        fn.argtypes, fn.restype = parameters, result
        return fn

    create = bind("create", pointer)
    destroy = bind("destroy", None, pointer)
    load = bind("load_source", ctypes.c_int, pointer, text, text, text, text)
    option = bind("set_option", ctypes.c_int, pointer, text, text)
    action = bind("action", text, pointer, text, text)
    error = bind("last_error", text, pointer)
    engine = create()
    if not engine:
        raise RuntimeError("tvbox_create failed")

    try:
        if args.log:
            option(engine, b"log_file", str(args.log.resolve()).encode())
            option(engine, b"log_level", b"debug")
        if load(engine, b"fixture", b"HostExtensionSpider", str(args.jar.resolve(strict=True)).encode(), b""):
            raise RuntimeError(error(engine).decode())
        with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
            server.hits = []
            server.cookies = []
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            port = server.server_port
            first, redirect = f"first.invalid:{port}", f"next.redirect.invalid:{port}"
            cases = [
                (f"http://{first}/plain", first, [(first, "/plain")]),
                (f"http://{first}/retry-502", first, [(first, "/retry-502")] * 2),
                (f"http://{first}/same", first, [(first, "/same"), (first, "/plain")]),
                (f"http://{first}/cross", redirect, [(first, "/cross"), (redirect, "/plain")]),
                (f"http://{first}/unmapped", None, [(first, "/unmapped")]),
                (f"system:http://127.0.0.1:{port}/plain", f"127.0.0.1:{port}", [(f"127.0.0.1:{port}", "/plain")]),
            ]
            try:
                for target, expected, hits in cases:
                    result = action(engine, b"fixture", f"dnsRequest:{target}".encode())
                    status = error(engine).decode()
                    expected_result = None if expected is None else expected.encode()
                    if result != expected_result or server.hits != hits or bool(status) != (expected is None):
                        raise RuntimeError(f"{target}: result={result!r}, hits={server.hits!r}, error={status!r}")
                    expected_cookies = [None] * len(hits)
                    if target.endswith("/same"):
                        expected_cookies[-1] = "fixture=redirect"
                    if server.cookies != expected_cookies:
                        raise RuntimeError(f"{target}: unexpected Cookie sequence {server.cookies!r}")
                    print(f"PASS {target}")
                    server.hits.clear()
                    server.cookies.clear()
                primary = f"jar.invalid:{port}"
                redirected = f"next.jar.invalid:{port}"
                for kind in ("jarDns", "lambdaDns"):
                    result = action(engine, b"fixture", f"{kind}:http://{primary}/jar-cross".encode())
                    expected = [(primary, "/jar-cross"), (redirected, "/plain")]
                    if result != redirected.encode() or server.hits != expected:
                        raise RuntimeError(f"{kind}: {result!r} {server.hits!r} {error(engine)!r}")
                    server.hits.clear()
                    for host, expected_error in [("empty.invalid", b"DNS lookup returned no addresses"),
                                                 ("error.invalid", b"fixture lookup error")]:
                        result = action(engine, b"fixture", f"{kind}:http://{host}:{port}/plain".encode())
                        if result != b"lookup:" + expected_error or server.hits:
                            raise RuntimeError(f"{kind} {host}: {result!r} {error(engine)!r}")
                    print(f"PASS {kind} address failover, redirect, and lookup errors")
            finally:
                server.shutdown()
                thread.join()
        if args.doh_url:
            for kind in ("dohGet", "dohPost", "dohDual"):
                result = action(engine, b"fixture", f"{kind}:{args.doh_url}".encode())
                if result is None:
                    raise RuntimeError(f"{kind}: {error(engine).decode()}")
                ipv4, ipv6 = map(int, result.split(b":"))
                if not ipv4 or bool(ipv6) != (kind == "dohDual"):
                    raise RuntimeError(f"{kind}: unexpected address counts {result!r}")
                print(f"PASS {kind} IPv4={ipv4} IPv6={ipv6}")
            result = action(engine, b"fixture", f"dohHttp:{args.doh_url}".encode())
            if result != b"ok":
                raise RuntimeError(f"dohHttp: {result!r} {error(engine).decode()}")
            print("PASS HTTPS request using DoH addresses")
    finally:
        destroy(engine)


if __name__ == "__main__":
    main()
