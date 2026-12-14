"""Exercise all-channel search through Tk and the native DLL against loopback CMS fixtures."""

import json
import sys
import tempfile
import threading
import tkinter as tk
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from types import SimpleNamespace
from urllib.parse import parse_qs, urlsplit
from unittest.mock import patch

from analyze_source import warm_native
from analyze_source_gui import AnalyzerWindow, DEFAULT_DLL
from probe_analyzer_source_history import wait_for_load


class CmsFixture(BaseHTTPRequestHandler):
    def do_GET(self):
        request = urlsplit(self.path)
        key = request.path.strip('/')
        params = parse_qs(request.query)
        self.server.calls.append((key, params))
        if key == 'broken':
            self.send_error(503)
            return
        items = [] if key == 'empty' else [{'vod_id': '1', 'vod_name': key, 'vod_remarks': 'fixture'}]
        if 'ids' in params:
            items[0]['vod_play_from'] = 'Fixture'
            items[0]['vod_play_url'] = f'Part 1$http://127.0.0.1:{self.server.server_port}/media/{key}.mp4'
        payload = json.dumps({'list': items}).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def log_message(self, *_):
        pass


def probe(work, server, dll):
    base = f'http://127.0.0.1:{server.server_port}'
    source = work / 'source.json'
    source.write_text(json.dumps({'urls': [{'url': 'left.json'}, {'url': 'right.json'}]}), encoding='utf-8')
    for filename, keys in (('left.json', ('first', 'empty', 'skipped')), ('right.json', ('second', 'broken'))):
        sites = [{'key': 'shared' if key in ('first', 'second') else key, 'name': key, 'type': 1,
                  'api': f'{base}/{key}', 'searchable': key != 'skipped'} for key in keys]
        (work / filename).write_text(json.dumps({'sites': sites}), encoding='utf-8')

    root = tk.Tk()
    app = AnalyzerWindow(root, work / 'settings.json')
    root.geometry('900x600')
    try:
        app.options.update(dll=str(dll), cache_dir=str(work / 'cache'), timeout='4')
        app.cloud_reuse.set(False)
        app.source.set(str(source))
        app.load.invoke()
        wait_for_load(app)
        assert len(app.channels) == 5

        app.keyword.set('probe word')
        app.filter.set('first')
        app.channel_tree.selection_set('site-0')
        root.update()
        assert app.chosen_channel().name == 'first' and app.search_all.instate(('!disabled',))
        assert app.search_all.winfo_rootx() + app.search_all.winfo_width() <= root.winfo_rootx() + root.winfo_width()
        app.search_all.invoke()
        wait_for_load(app)
        assert app.source_search_counts == (4, 4, 2, 1, 1), (app.source_search_counts, app.source_search_errors)
        assert app.notebook.select() == str(app.source_search_panel)
        assert app.source_search_tree.winfo_width() >= 380
        assert {key for key, _ in server.calls} == {'first', 'second', 'broken', 'empty'}, server.calls
        assert all(params.get('wd') == ['probe word'] for _, params in server.calls), server.calls
        assert app.source_search_errors
        error_row = next(iter(app.source_search_errors))
        app.source_search_tree.selection_set(error_row)
        root.update()
        assert app.source_search_error.get() and app.source_search_play.instate(('disabled',))

        row = next(row for row, (channel, _, _) in app.source_search_items.items() if channel.name == 'second')
        app.source_search_tree.selection_set(row)
        root.update()
        assert app.source_search_play.instate(('!disabled',))
        assert app.chosen_channel().name == 'first'
        with patch('analyze_source_gui.locate_potplayer', return_value=work / 'PotPlayer.exe'), \
             patch('analyze_source.launch_potplayer') as launch:
            app.source_search_play.invoke()
            wait_for_load(app)
            launch.assert_called_once_with(work / 'PotPlayer.exe', base + '/media/second.mp4')
        assert [(key, params['ids']) for key, params in server.calls if 'ids' in params] == [('second', ['1'])]

        started, release = threading.Event(), threading.Event()

        def delayed(_channel, _args, check_cancel):
            started.set()
            release.wait(5)
            check_cancel()
            return (None, None), ''

        with patch('analyze_source_gui.search_channel', delayed):
            app.search_all.invoke()
            try:
                assert started.wait(2)
                app.stop.invoke()
            finally:
                release.set()
                wait_for_load(app)
        assert app.cancel.is_set() and app.source_search_counts == (0, 4, 0, 0, 1)

        app.source.set(str(work / 'left.json'))
        app.load.invoke()
        wait_for_load(app)
        assert len(app.channels) == 3 and app.source_search_counts is None
        assert not app.source_search_tree.get_children()
    finally:
        app.close()


if __name__ == '__main__':
    dll = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else DEFAULT_DLL
    assert dll.is_file(), dll
    with tempfile.TemporaryDirectory() as directory, ThreadingHTTPServer(('127.0.0.1', 0), CmsFixture) as server:
        server.calls = []
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()

        def warm_cms(probe, args, folder, report, config, ext, cookies, _relay, approval, check_cancel):
            # The real DLL only allows requests to the loopback port declared by its host.
            fixture = SimpleNamespace(port=server.server_port)
            return warm_native(probe, args, folder, report, config, ext, cookies, fixture, approval, check_cancel)

        try:
            with patch('analyze_source.warm_native', warm_cms):
                probe(Path(directory), server, dll)
        finally:
            server.shutdown()
            thread.join()
    print('PASS: native all-channel search, branch coverage, skip/failure handling, playback routing and stop')
