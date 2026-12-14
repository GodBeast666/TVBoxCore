"""Background Windows Tk regression for directory shortcuts, cache control and window memory."""

import io
import json
import subprocess
import sys
import tempfile
import tkinter as tk
from argparse import Namespace
from contextlib import contextmanager
from dataclasses import replace
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread
from unittest.mock import Mock, patch
from zipfile import ZipFile

from analyze_source import warm_native, write_report
from analyze_source_gui import AnalyzerWindow, DEFAULT_WINDOW_SIZE, FIELDS, MIN_WINDOW_SIZE
from probe_analyzer_source_history import wait_for_load
from source_analyzer_settings import PROJECT_DIR, read_settings
from source_inventory import Channel, discover, prepare_jar


def open_window(settings):
    root = tk.Tk()
    root.withdraw()
    root.attributes('-alpha', 0.0, '-disabled', True)
    app = AnalyzerWindow(root, settings)
    root.deiconify()
    root.update()
    return app


@contextmanager
def advanced_dialog(app):
    real_toplevel = tk.Toplevel

    def hidden_toplevel(parent):
        dialog = real_toplevel(parent)
        dialog.attributes('-alpha', 0.0, '-disabled', True)
        return dialog

    with patch('analyze_source_gui.tk.Toplevel', side_effect=hidden_toplevel):
        app.edit_options()
    dialog = next(w for w in app.root.winfo_children() if isinstance(w, real_toplevel))
    try:
        outer, = dialog.winfo_children()
        yield outer.children['parameters'], outer.children['actions']
    finally:
        if dialog.winfo_exists():
            dialog.destroy()


def probe_header(app):
    root = app.root
    header = root.children['header_actions']
    assert header.grid_info()['row'] == 0
    assert app.cache_check.master is app.clear_cache_button.master is app.settings.master is header
    assert app.status_label.master is not header
    title = next(w for w in root.winfo_children() if w.winfo_class() == 'TLabel')
    for width, height in (MIN_WINDOW_SIZE, DEFAULT_WINDOW_SIZE):
        root.geometry(f'{width}x{height}')
        root.update()
        assert title.winfo_x() + title.winfo_width() < header.winfo_x()
        assert header.winfo_x() + header.winfo_width() < root.winfo_width()
        assert app.cache_check.winfo_x() + app.cache_check.winfo_width() < app.clear_cache_button.winfo_x()
        assert app.clear_cache_button.winfo_x() + app.clear_cache_button.winfo_width() < app.settings.winfo_x()
    with patch('analyze_source_gui.messagebox.askokcancel', return_value=False) as confirm:
        app.clear_cache_button.invoke()
        confirm.assert_called_once()


def probe_folders(app, work):
    with advanced_dialog(app) as (notebook, _):
        buttons = {w.winfo_name(): w for tab in notebook.tabs()
                   for w in notebook.nametowidget(tab).winfo_children() if w.winfo_name().startswith('open_')}
        paths = {f'open_{key}': kind for key, _, kind in FIELDS if kind in ('file', 'dir')}
        assert buttons.keys() == paths.keys()
        for key, button in buttons.items():
            assert button.cget('image') and str(button.cget('compound')) == 'image'
            entry = button.master.nametowidget(key.removeprefix('open_'))
            assert button.grid_info()['column'] == entry.grid_info()['column'] + 1
            assert button.grid_info()['row'] == entry.grid_info()['row']
            entry.delete(0, 'end')
            with patch('analyze_source_gui.os.startfile') as startfile, patch(
                    'analyze_source_gui.messagebox.showerror') as error:
                assert button.instate(('disabled',))
                button.invoke()
                startfile.assert_not_called()
                error.assert_not_called()
                file_field = paths[key] == 'file'
                entry.insert(0, 'tests/fixture.dll' if file_field else 'tests')
                assert button.instate(('!disabled',))
                button.invoke()
                startfile.assert_called_once_with(PROJECT_DIR / 'tests')
                entry.delete(0, 'end')
                missing = work / 'missing'
                entry.insert(0, str(missing / 'fixture.dll' if file_field else missing))
                button.invoke()
                assert startfile.call_count == 1
                error.assert_called_once()


def advanced_cache_check(notebook):
    panel = notebook.nametowidget(notebook.tabs()[0])
    check = panel.children['cache_enabled']
    assert notebook.tab(panel, 'text') == '常用'
    assert check.grid_info()['row'] == panel.children['cache_dir'].grid_info()['row'] + 1
    return check


def probe_advanced_cache(app):
    for action, expected in (('取消', True), ('应用', False)):
        with advanced_dialog(app) as (notebook, actions):
            check = advanced_cache_check(notebook)
            assert check.instate(('selected',))
            check.invoke()
            assert not check.instate(('selected',))
            assert app.cache_enabled.get() and app.cache_check.instate(('selected',))
            next(w for w in actions.winfo_children() if w.cget('text') == action).invoke()
        assert app.cache_enabled.get() is expected
        assert app.cache_check.instate(('selected',)) == expected
        assert read_settings(app.settings_path)['cache_enabled'] is expected
    assert app.arguments(app.options).cache_dir is None and app.cloud_reuse.get()
    app.cache_check.invoke()
    with advanced_dialog(app) as (notebook, _):
        assert advanced_cache_check(notebook).instate(('selected',))


APPROVAL_CHANNEL = Channel(('fixture',), 'https://example.test/subscription',
                           {'key': 'one', 'api': 'csp_Fixture'}, '')
APPROVAL_JAR = '1' * 64


def set_approval(app, enable, action='应用', key='remember_cloud_approval'):
    with advanced_dialog(app) as (notebook, actions):
        panel = next(notebook.nametowidget(tab) for tab in notebook.tabs()
                     if notebook.tab(tab, 'text') == '播放与网盘')
        check = panel.children[key]
        if check.instate(('selected',)) != enable:
            check.invoke()
        assert check.instate(('selected',)) == enable
        next(w for w in actions.winfo_children() if w.cget('text') == action).invoke()


def probe_cloud_grants(app):
    quark = ('quarkCookie',)
    with patch('analyze_source_gui.messagebox.askyesno', return_value=True) as confirm:
        assert app.remember_cloud_approval.get()
        assert app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, quark)
        assert app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, quark)
        confirm.assert_called_once()
        assert read_settings(app.settings_path)['cloud_approvals'] == sorted(app.cloud_approvals)
        confirm.return_value = False
        assert not app.approve_spider_cloud(APPROVAL_CHANNEL, '2' * 64, quark)
        other = replace(APPROVAL_CHANNEL, site={'key': 'two', 'api': APPROVAL_CHANNEL.api})
        assert not app.approve_spider_cloud(other, APPROVAL_JAR, quark)
        edited = replace(APPROVAL_CHANNEL, site={**APPROVAL_CHANNEL.site, 'ext': 'updated'})
        assert not app.approve_spider_cloud(edited, APPROVAL_JAR, quark)
        assert not app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, (*quark, 'ucCookie'))
        assert confirm.call_count == 5
        assert not app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, ('unrecognized',))
        app.cancel.set()
        try:
            assert not app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, quark)
        finally:
            app.cancel.clear()
        assert confirm.call_count == 5
        set_approval(app, False, '取消')
        assert app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, quark)
        set_approval(app, False)
        assert not app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, quark)
        assert confirm.call_count == 6 and not read_settings(app.settings_path)['remember_cloud_approval']
        set_approval(app, True)
        assert app.approve_spider_cloud(APPROVAL_CHANNEL, APPROVAL_JAR, quark)
        assert confirm.call_count == 6


def probe_default_cloud_grants(app):
    fields = ('quarkCookie', 'ucCookie')
    other = replace(APPROVAL_CHANNEL, site={'key': 'new-channel', 'api': APPROVAL_CHANNEL.api})
    assert not app.auto_cloud_approval.get()  # Legacy remember=true does not silently opt in.
    remembered = app.cloud_approvals.copy()
    with patch('analyze_source_gui.messagebox.askyesno', return_value=False) as confirm:
        set_approval(app, True, '取消', key='auto_cloud_approval')
        assert not app.auto_cloud_approval.get()
        set_approval(app, True, key='auto_cloud_approval')
        assert read_settings(app.settings_path)['auto_cloud_approval'] is True
        assert app.approve_spider_cloud(other, '2' * 64, fields)  # First use, new JAR and provider.
        assert app.approve_spider_cloud(APPROVAL_CHANNEL, '3' * 64, fields)
        assert not app.approve_spider_cloud(other, '2' * 64, ('unknownCookie',))
        assert not app.approve_spider_cloud(other, '2' * 64, ())
        app.cancel.set()
        try:
            assert not app.approve_spider_cloud(other, '2' * 64, fields)
        finally:
            app.cancel.clear()
        app.cloud_reuse.set(False)
        try:
            assert not app.approve_spider_cloud(other, '2' * 64, fields)
        finally:
            app.cloud_reuse.set(True)
        confirm.assert_not_called()
        assert app.cloud_approvals == remembered
        set_approval(app, False, key='auto_cloud_approval')
        assert not app.approve_spider_cloud(other, '2' * 64, fields)
        confirm.assert_called_once()
        set_approval(app, True, key='auto_cloud_approval')


def probe_initialization_status(app, work):
    init = {'阶段': '加载与初始化', '方法': 'load_config / __warm__', '差分': '单侧或未执行',
            'DLL': {'状态': '失败'}, 'JVM': {'状态': '未执行'}}
    app.add_stage(init)
    app.finish_report({'阶段': [init], '说明': []}, work, 'fixture')
    assert app.status.get() == '频道初始化未通过 · 未请求频道内容 · 已保存报告'
    app.clear_result()
    app.output = None


def probe_cache(app, work):
    buf = io.BytesIO()
    with ZipFile(buf, 'w') as archive:
        archive.writestr('com/github/catvod/spider/Fixture.class', b'fixture')
    contents = buf.getvalue()
    requests = []

    class Fixture(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            tag = self.headers.get('If-None-Match')
            requests.append(tag)
            self.send_response(304 if tag == '"fixture"' else 200)
            self.send_header('ETag', '"fixture"')
            self.end_headers()
            if not tag:
                self.wfile.write(contents)

    with ThreadingHTTPServer(('127.0.0.1', 0), Fixture) as server:
        thread = Thread(target=server.serve_forever)
        thread.start()
        try:
            cache = work / 'cache'
            app.options['cache_dir'] = str(cache)
            url = f'http://127.0.0.1:{server.server_port}/spider.jar'
            app.source.set(url)
            assert app.cache_enabled.get()
            for _ in range(2):
                app.load.invoke()
                wait_for_load(app)
                assert len(app.channels) == 1
            assert requests == [None, '"fixture"']
            cached_channels, _, _ = discover(url, 3, 1, 2, retain_direct_cache=True, cache_dir=cache)
            assert cached_channels[0].direct_cache
            before = {p: (p.stat().st_mtime_ns, p.read_bytes()) for p in cache.rglob('*') if p.is_file()}
            assert len(before) == 2
            app.cache_check.invoke()
            app.load.invoke()
            wait_for_load(app)
            args = app.arguments(app.options)
            assert len(app.channels) == 1 and args.cache_dir is None and args.reuse_cloud_cookies
            folder = work / 'temporary-job'
            folder.mkdir()
            metadata = {}
            carrier, _ = prepare_jar(cached_channels[0], '', folder, 3, metadata, args.cache_dir)
            assert carrier.read_bytes() == contents and requests[-2:] == [None, None]
            assert '本地缓存路径' not in metadata
            assert before == {p: (p.stat().st_mtime_ns, p.read_bytes()) for p in cache.rglob('*') if p.is_file()}
            probe = Mock(return_value=None)
            warm_native(probe, Namespace(cache_dir=None, timeout=3), folder, {}, {}, '', [], None, None, lambda: None)
            runtime = probe.call.call_args.args[1]
            assert runtime[3] == str(folder / 'runtime-cache') and runtime[5] == '0'
            report = {'阶段': [], '频道': {'名称': 'fixture', '键': 'fixture', '类型': 'JAR/DEX', '层级': 'fixture'},
                      '说明': [], '载体': metadata, '_carrier_files': {'本地缓存路径': carrier}}
            output = work / 'report'
            write_report(report, output, None)
            artifact = Path(report['载体']['本地缓存路径'])
            assert artifact.is_relative_to(output) and artifact.read_bytes() == contents
        finally:
            server.shutdown()
            thread.join()


def probe(work, stage):
    settings = work / 'settings.json'
    if stage == 'offscreen':
        settings.write_text(json.dumps({'window_layout': {'bounds': [1140, 720, 30000, 30000]}}), encoding='utf-8')
    app = open_window(settings)
    root = app.root
    try:
        if stage == 'save':
            probe_header(app)
            probe_folders(app, work)
            probe_advanced_cache(app)
            probe_cloud_grants(app)
            probe_default_cloud_grants(app)
            probe_initialization_status(app, work)
            probe_cache(app, work)
            root.geometry('1110x690+83+54')
            root.update()
            app.workspace.sashpos(0, 365)
            app.channel_tree.column('kind', width=75)
        elif stage == 'restore':
            assert root.geometry() == '1110x690+83+54', root.geometry()
            assert app.workspace.sashpos(0) == 365 and app.channel_tree.column('kind', 'width') == 75
            assert not app.cache_enabled.get() and app.cloud_reuse.get() and app.auto_cloud_approval.get()
            with patch('analyze_source_gui.messagebox.askyesno') as confirm:
                assert app.approve_spider_cloud(APPROVAL_CHANNEL, '4' * 64, ('quarkCookie', 'ucCookie'))
                confirm.assert_not_called()
            with advanced_dialog(app) as (notebook, _):
                assert not advanced_cache_check(notebook).instate(('selected',))
            root.state('zoomed')
            root.update()
            app.workspace.sashpos(0, 427)
        elif stage == 'zoomed':
            assert root.state() == 'zoomed' and app.workspace.sashpos(0) == 427
            assert read_settings(settings)['window_layout']['bounds'] == [1110, 690, 83, 54]
            root.state('normal')
            root.update()
            assert root.geometry() == '1110x690+83+54', root.geometry()
        else:
            assert 0 <= root.winfo_x() < root.winfo_screenwidth()
            assert 0 <= root.winfo_y() < root.winfo_screenheight()
    finally:
        app.close()


if __name__ == '__main__':
    if len(sys.argv) > 1:
        probe(Path(sys.argv[1]), sys.argv[2])
    else:
        with tempfile.TemporaryDirectory() as directory:
            for stage in ('save', 'restore', 'zoomed', 'offscreen'):
                subprocess.run([sys.executable, '-B', __file__, directory, stage], check=True, timeout=30)
        print('PASS: header cache controls, settings sync, scoped and opt-in default cloud approval, folder shortcuts, cache behavior, layout restart and off-screen recovery')
