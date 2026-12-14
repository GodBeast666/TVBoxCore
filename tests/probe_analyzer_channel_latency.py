"""Exercise row refresh and all-channel latency with native loopback fixtures."""

import json
import sys
import tempfile
import threading
import tkinter as tk
from http.server import ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from analyze_source import warm_native
from analyze_source_gui import AnalyzerWindow, DEFAULT_DLL, LATENCY_GREEN
from probe_analyzer_source_history import wait_for_load
from probe_analyzer_source_search import CmsFixture


def probe(work, server, dll):
    base = f'http://127.0.0.1:{server.server_port}'
    source = work / 'source.json'
    sites = [{'key': key, 'name': key, 'type': 1, 'api': f'{base}/{key}'} for key in ('first', 'empty', 'broken')]
    sites.append({'key': 'script', 'name': 'script', 'type': 3, 'api': './script.js'})
    source.write_text(json.dumps({'sites': sites}), encoding='utf-8')

    def warm_loopback(probe, args, folder, report, config, ext, cookies, _relay, approval, check_cancel):
        return warm_native(probe, args, folder, report, config, ext, cookies,
                           SimpleNamespace(port=server.server_port), approval, check_cancel)

    root = tk.Tk()
    root.attributes('-alpha', 0)
    root.attributes('-disabled', True)
    errors = []
    root.report_callback_exception = lambda _kind, error, _traceback: errors.append(error)
    app = AnalyzerWindow(root, work / 'settings.json')
    root.geometry('900x600')
    try:
        app.options.update(dll=str(dll), cache_dir=str(work / 'cache'), timeout='4')
        app.cloud_reuse.set(False)
        app.source.set(str(source))
        app.load.invoke()
        wait_for_load(app)
        root.update()
        assert len(app.channels) == 4 and len(app.latency_controls) == 4
        tree = app.channel_tree
        branch = tree.get_children()[0]
        assert branch not in app.latency_controls
        row = 'site-0'
        label, button = app.latency_controls[row]
        assert label.winfo_x() >= sum(tree.bbox(row, '#0')[::2])
        assert label.winfo_x() + label.winfo_width() < button.winfo_x()
        assert button.winfo_x() + button.winfo_width() <= tree.winfo_width()

        with patch('analyze_source.warm_native', warm_loopback):
            tree.selection_set('site-1')
            root.update()
            button.invoke()
            root.update()
            wait_for_load(app)
            root.update()
            assert server.calls == [('first', {})], server.calls
            assert tree.selection() == ('site-1',)
            assert app.channel_latencies[0][0] >= 1
            assert label.cget('foreground') == LATENCY_GREEN and label.cget('text').endswith(' ms')

            server.calls.clear()
            app.filter.set('first')
            root.update()
            assert set(app.latency_controls) == {'site-0'}
            app.measure_all.invoke()
            wait_for_load(app)
            root.update()
            assert {key for key, _ in server.calls} == {'first', 'empty', 'broken'}, server.calls
            assert all(not query for _, query in server.calls), server.calls
            assert '2 成功 / 1 失败 / 1 跳过' in app.status.get(), app.status.get()
            assert '用时' in app.footer_status.get()

        app.filter.set('')
        root.update()
        assert app.latency_controls['site-2'][0].cget('text') == '失败'
        assert app.latency_controls['site-2'][0].cget('foreground') != LATENCY_GREEN
        assert app.latency_controls['site-3'][0].cget('text') == '未测'

        started, release = threading.Event(), threading.Event()

        def delayed(_channel, _args, cancel):
            started.set()
            release.wait(5)
            cancel()
            return 500, ''

        previous = app.channel_latencies[0]
        with patch('analyze_source_gui.measure_channel_latency', delayed):
            app.latency_controls[row][1].invoke()
            try:
                assert started.wait(2)
                root.update()
                assert app.latency_controls[row][0].cget('text') == '测速中'
                assert app.measure_all.instate(('disabled',))
                app.stop_task()
            finally:
                release.set()
                wait_for_load(app)
        assert '测速已停止' in app.status.get() and app.channel_latencies[0] == previous

        source.write_text(json.dumps({'sites': [
            {'key': str(i), 'name': f'Channel {i}', 'type': 1, 'api': f'{base}/first'} for i in range(35)]}),
            encoding='utf-8')
        app.load.invoke()
        wait_for_load(app)
        tree.yview_moveto(1)
        root.update()
        assert 'site-34' in app.latency_controls and 'site-0' not in app.latency_controls
        assert not app.channel_latencies and not errors, errors
    finally:
        app.close()


if __name__ == '__main__':
    dll = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else DEFAULT_DLL
    assert dll.is_file(), dll
    with tempfile.TemporaryDirectory() as temp, ThreadingHTTPServer(('127.0.0.1', 0), CmsFixture) as server:
        server.calls = []
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            probe(Path(temp), server, dll)
        finally:
            server.shutdown()
            thread.join()
    print('PASS: native homepage timing, single row, batch with filter, failures, cancellation, scroll and reload')
