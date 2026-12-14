"""Stop real blocked subprocesses and HTTP downloads without waiting for timeouts."""

import json
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from unittest.mock import patch

from probe_analyzer_source_history import wait_for_load
from probe_analyzer_workspace import open_window
from source_probe_runtime import Session


def stop(app):
    started = time.monotonic()
    app.stop.invoke()
    wait_for_load(app)
    elapsed = time.monotonic() - started
    assert elapsed < 2, (elapsed, app.status.get())
    assert '已停止' in app.status.get(), app.status.get()
    assert app.load.instate(('!disabled',))
    return elapsed


def blocked_probes(app, work):
    source = work / 'channels.json'
    source.write_text(json.dumps({'sites': [{'key': str(i), 'type': 1,
                        'api': f'http://127.0.0.1:1/{i}'} for i in range(5)]}), encoding='utf-8')
    app.source.set(str(source))
    app.load.invoke()
    wait_for_load(app)
    app.keyword.set('fixture')
    app.options.update(workers='2', timeout='60')
    assert len(app.channels) == 5

    for name, button in [('measure_channel_latency', app.measure_all), ('search_channel', app.search_all)]:
        ready = threading.Event()
        lock = threading.Lock()
        sessions = []
        markers = []

        def task(channel, args, check):
            marker = work / f'{name}-{channel.key}.ready'
            script = 'import sys,time; from pathlib import Path; input(); Path(sys.argv[1]).touch(); time.sleep(60)'
            session = Session([sys.executable, '-B', '-c', script, marker], marker.with_suffix('.log'),
                              check_cancel=check)
            try:
                with lock:
                    sessions.append(session)
                    markers.append(marker)
                    if len(sessions) == 2:
                        ready.set()
                session.call('homeContent' if name == 'measure_channel_latency' else 'searchContent', [], args.timeout)
                raise AssertionError('the probe should not return normally')
            finally:
                session.close()

        with patch(f'analyze_source_gui.{name}', task):
            button.invoke()
            assert ready.wait(4)
            deadline = time.monotonic() + 4
            while not all(marker.exists() for marker in markers):
                assert time.monotonic() < deadline, markers
                time.sleep(.01)
            elapsed = stop(app)
        assert len(sessions) == 2 and all(s.process.poll() is not None for s in sessions)
        assert not app.latency_pending
        print(f'PASS: {name} stopped both running probes in {elapsed:.2f}s; no new probes')


def blocked_subscriptions(app, work):
    ready, release = threading.Event(), threading.Event()
    lock = threading.Lock()
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            with lock:
                requests.append(self.path)
                if len(requests) == 2:
                    ready.set()
            if self.path == '/headers':
                release.wait(15)
            else:
                self.send_response(200)
                self.send_header('Content-Length', '100')
                self.end_headers()
                self.wfile.write(b'{')
                self.wfile.flush()
                release.wait(15)

    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            base = f'http://127.0.0.1:{server.server_port}'
            source = work / 'subscriptions.json'
            source.write_text(json.dumps({'urls': [base + part for part in ('/headers', '/body', '/unused')]}),
                              encoding='utf-8')
            app.source.set(str(source))
            app.load.invoke()
            assert ready.wait(4)
            elapsed = stop(app)
            assert set(requests) == {'/headers', '/body'}, requests
            assert not app.channels
            print(f'PASS: stalled subscription downloads stopped in {elapsed:.2f}s; third URL not requested')
        finally:
            release.set()
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        app = open_window(work / 'settings.json')
        try:
            blocked_probes(app, work)
            blocked_subscriptions(app, work)
        finally:
            app.close()
