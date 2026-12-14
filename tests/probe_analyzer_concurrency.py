"""Verify the analyzer worker setting against background Tk and loopback requests."""

import json
import tempfile
import threading
import tkinter as tk
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from unittest.mock import patch

from probe_analyzer_source_history import wait_for_load
from probe_analyzer_workspace import open_window
from source_analyzer_settings import read_settings
from source_inventory import discover


def configure_workers(app, settings):
    toplevel = tk.Toplevel

    def hidden(parent):
        dialog = toplevel(parent)
        dialog.attributes('-alpha', 0.0, '-disabled', True)
        return dialog

    with patch('analyze_source_gui.tk.Toplevel', side_effect=hidden):
        app.edit_options()
    dialog = next(w for w in app.root.winfo_children() if isinstance(w, toplevel))
    outer = dialog.winfo_children()[0]
    notebook = outer.nametowidget('parameters')
    entry = notebook.nametowidget(notebook.tabs()[0]).nametowidget('workers')
    apply = next(w for w in outer.nametowidget('actions').winfo_children() if str(w.cget('style')) == 'Accent.TButton')
    assert entry.get() == '4'
    app.tvb_core.set(False)
    with patch('analyze_source_gui.messagebox.showerror') as error:
        for value in ('0', '17', '1.5', ''):
            entry.set(value)
            apply.invoke()
        assert error.call_count == 4
        assert app.options['workers'] == '4'
        entry.set('3')
        apply.invoke()
    assert read_settings(settings)['advanced']['workers'] == '3'
    app.tvb_core.set(True)


def probe_channel_jobs(app, source):
    app.source.set(str(source))
    app.load.invoke()
    wait_for_load(app)
    assert len(app.channels) == 6
    app.keyword.set('fixture')

    def exercise(name, button, workers, result, *, stop=False):
        app.options['workers'] = str(workers)
        release, started = threading.Event(), threading.Event()
        lock = threading.Lock()
        active = count = peak = 0

        def task(_channel, args, check_cancel):
            nonlocal active, count, peak
            assert args.workers == workers
            with lock:
                active += 1
                count += 1
                peak = max(peak, active)
                if active == workers:
                    started.set()
            try:
                assert release.wait(5)
                check_cancel()
                return result
            finally:
                with lock:
                    active -= 1

        with patch(f'analyze_source_gui.{name}', task):
            button.invoke()
            try:
                assert started.wait(3), app.status.get()
                if stop:
                    app.stop_task()
            finally:
                release.set()
                wait_for_load(app)
        assert active == 0 and peak == workers and count == (workers if stop else 6), (active, peak, count)

    for workers in (1, 3):
        exercise('measure_channel_latency', app.measure_all, workers, (12, ''))
        assert len(app.channel_latencies) == 6 and all(result == (12, '') for result in app.channel_latencies.values())
        exercise('search_channel', app.search_all, workers, (({'list': []}, None), ''))
        assert app.source_search_counts == (6, 6, 0, 0, 0)
    exercise('measure_channel_latency', app.measure_all, 2, (12, ''), stop=True)
    assert not app.latency_pending and app.cancel.is_set()
    exercise('search_channel', app.search_all, 2, (({'list': []}, None), ''), stop=True)
    assert app.source_search_counts == (0, 6, 0, 0, 0) and app.cancel.is_set()


def probe_child_feeds(work):
    lock = threading.Lock()
    calls = []
    active = peak = 0
    first_wave = None

    class Fixture(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            nonlocal active, peak
            with lock:
                calls.append(self.path)
                active += 1
                peak = max(peak, active)
            try:
                if first_wave is not None and self.path in ('/a', '/b', '/c'):
                    first_wave.wait(4)
            finally:
                with lock:
                    active -= 1
            if self.path == '/bad':
                self.send_error(404)
                return
            document = {'sites': [{'api': '/api', 'key': self.path}]}
            if self.path == '/a':
                document['urls'] = ['/nested', '/a']
            data = json.dumps(document).encode()
            self.send_response(200)
            self.end_headers()
            self.wfile.write(data)

    with ThreadingHTTPServer(('127.0.0.1', 0), Fixture) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            base = f'http://127.0.0.1:{server.server_port}'
            source = work / 'children.json'
            source.write_text(json.dumps({'urls': [base + x for x in ('/a', '/b', '/c', '/b', '/bad')]}), encoding='utf-8')
            serial = discover(str(source), 6, 5, 20, cache_dir=None)
            assert peak == 1 and calls.count('/b') == 1
            calls.clear()
            peak = 0
            first_wave = threading.Barrier(3)
            parallel = discover(str(source), 6, 5, 20, cache_dir=None, workers=3)
            assert peak == 3 and calls.count('/b') == 1, (peak, calls)
            assert parallel == serial
            assert [channel.key for channel in parallel[0]] == ['/a', '/nested', '/b', '/c', '/b']
            assert len(parallel[1]) == 2  # Cycle plus the failed branch.
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        source = work / 'source.json'
        source.write_text(json.dumps({'sites': [{'name': f'Channel {i}', 'key': str(i), 'type': 1,
                                                 'api': f'http://127.0.0.1:1/{i}'} for i in range(6)]}), encoding='utf-8')
        settings = work / 'settings.json'
        app = open_window(settings)
        try:
            configure_workers(app, settings)
            probe_channel_jobs(app, source)
        finally:
            app.close()
        probe_child_feeds(work)
    print('PASS: worker setting validation, serial/concurrent speed and search, cancellation, ordered child feeds')
