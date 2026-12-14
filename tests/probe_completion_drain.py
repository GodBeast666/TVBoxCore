"""Native CompletionService winner must survive a late in-flight HTTP request."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import subprocess
import tempfile
from threading import Event, Thread
from time import perf_counter, sleep
from zipfile import ZipFile

from probe_worker_url_parallel import probe


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('runtime', type=Path)
    cli.add_argument('dll', type=Path)
    cli.add_argument('--expect-legacy', action='store_true')
    cli.add_argument('--unconsumed', action='store_true')
    args = cli.parse_args()
    runtime = args.runtime.resolve(strict=True)
    fixture = Path(__file__).resolve().parent / 'fixtures/CompletionDrainSpider.smali'
    slow_started, slow_finished = Event(), Event()
    winner_sent, disconnected = Event(), Event()
    expect_failure = args.expect_legacy or args.unconsumed

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            slow = self.path.endswith('/slow')
            length = (120 if args.unconsumed else 60) if slow else 1
            if not slow and not slow_started.wait(2):
                self.send_error(500)
                return
            self.send_response(200)
            self.send_header('Content-Length', str(length))
            self.end_headers()
            for _ in range(length):
                try:
                    self.wfile.write(b'B' if slow else b'A')
                    self.wfile.flush()
                except OSError:
                    disconnected.set()
                    return
                if slow:
                    slow_started.set()
                    sleep(0.1)  # Below the 500 ms loopback per-read timeout; total is ~6 s.
            (slow_finished if slow else winner_sent).set()

    with tempfile.TemporaryDirectory(prefix='tvbox-completion-drain-') as temp:
        folder = Path(temp)
        dex, jar = folder / 'classes.dex', folder / 'fixture.jar'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
            thread = Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                started = perf_counter()
                try:
                    response, ms = probe(args.dll.resolve(strict=True), jar, folder / 'cache', server.server_port,
                                         spider='CompletionDrainSpider', suffix='/unconsumed' if args.unconsumed else '')
                except RuntimeError as exc:
                    if not expect_failure or 'Java worker did not finish before the host call ended' not in str(exc):
                        raise
                    response, ms = None, round((perf_counter() - started) * 1000, 1)
                log = (folder / 'native.log').read_text(encoding='utf-8', errors='replace')
                used_grace = 'draining completed result:' in log
                cut_short = args.unconsumed and not args.expect_legacy
                slow_ok = (disconnected.wait(1) and ms < 8000) if cut_short else slow_finished.wait(.5)
                if (used_grace != (not expect_failure) or not winner_sent.is_set() or
                        not slow_ok or response != (None if expect_failure else {'winner': True})):
                    raise AssertionError(log)
                print(json.dumps({'winner': response, 'worker_grace': used_grace, 'elapsed_ms': ms}))
            finally:
                server.shutdown()
                thread.join()


if __name__ == '__main__':
    main()
