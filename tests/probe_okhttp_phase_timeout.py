"""Exercise two OkHttp read budgets on the same loopback server and WinHTTP session."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import subprocess
import tempfile
from threading import Thread
from time import perf_counter, sleep
from zipfile import ZipFile

from probe_worker_url_parallel import probe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path)
    parser.add_argument('--legacy', action='store_true')
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    fixture = Path(__file__).resolve().parent / 'fixtures/PhaseTimeoutSpider.smali'

    arrivals = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            arrivals.append(perf_counter())
            try:
                if self.path == '/headers':
                    sleep(.25)
                chunks = 9 if self.path == '/progress' else 2
                self.send_response(200)
                self.send_header('Content-Length', str(chunks))
                self.end_headers()
                for index in range(chunks):
                    if index and self.path != '/headers':
                        sleep(.018 if self.path == '/progress' else .25)
                    self.wfile.write(b'A')
                    self.wfile.flush()
            except OSError:
                pass  # Short-budget client already closed its request.

    with tempfile.TemporaryDirectory(dir=args.dll.resolve().parent.parent) as work, ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        folder = Path(work)
        jar, dex = folder / 'fixture.jar', folder / 'classes.dex'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            for case in ('headers', 'body', 'progress'):
                arrivals.clear()
                result, elapsed = probe(args.dll.resolve(strict=True), jar, folder / case, server.server_port,
                                        spider='PhaseTimeoutSpider', suffix='/' + case)
                gap = (arrivals[1] - arrivals[0]) * 1000 if len(arrivals) == 2 else -1
                expect_timeout = not args.legacy and case != 'progress'
                print(case, result, f'first_to_second_ms={gap:.1f}', f'total_ms={elapsed}')
                if (len(arrivals) != 2 or
                    result.get('result') != ('scoped timeout' if expect_timeout else 'ignored timeout') or
                    (expect_timeout and not 40 <= gap < 210)):
                    raise AssertionError(f'{case}: requests={len(arrivals)}, interval_ms={gap:.1f}')
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()

