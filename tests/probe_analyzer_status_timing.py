"""Exercise the Tk footer clock with a hidden window and local fixtures only."""

import json
import re
import tempfile
import threading
import tkinter as tk
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from analyze_source_gui import AnalyzerWindow
from probe_analyzer_source_history import wait_for_load


def probe(work):
    source = work / 'source.json'
    source.write_text(json.dumps({'sites': [{'key': 'test', 'api': 'csp_Test', 'type': 3}]}), encoding='utf-8')
    root = tk.Tk()
    root.withdraw()
    callback_errors = []
    root.report_callback_exception = lambda _kind, error, _traceback: callback_errors.append(error)
    app = AnalyzerWindow(root, work / 'settings.json')

    def assert_finished(message):
        value = app.footer_status.get()
        assert value.startswith(message), value
        assert re.search(r' · 用时 \d+\.\d{2} 秒$', value), value
        assert app.job_started_at is None
        return value

    try:
        assert app.footer_status.get() == '就绪'
        app.source.set(str(source))
        app.load.invoke()
        wait_for_load(app)
        assert_finished('已加载 1 个频道')
        app.channel_tree.selection_set('site-0')
        app.channel_selected()

        def fake_analysis(_channel, args, _notes, output, progress, _check_cancel):
            progress('phase', '搜索' if args.search_only else '首页')
            output.mkdir()
            (output / 'report.md').write_text('fixture report', encoding='utf-8')
            return {'说明': []}

        for search in (False, True):
            app.keyword.set('fixture' if search else '')
            with patch('analyze_source_gui.run_analysis', fake_analysis), patch(
                    'analyze_source_gui.default_output', return_value=work / ('search' if search else 'channel')):
                app.run_channel(search=search)
                wait_for_load(app)
            assert_finished('已保存报告')

        started, release = threading.Event(), threading.Event()
        clock = SimpleNamespace(now=10.0, monotonic=lambda: clock.now)

        def delayed_search(_channel, _args, cancel):
            started.set()
            release.wait(5)
            cancel()
            return ({'list': []}, None), ''

        with patch('analyze_source_gui.search_channel', delayed_search), patch('analyze_source_gui.time', clock):
            app.search_all.invoke()
            try:
                assert started.wait(2)
                assert app.footer_status.get().endswith('已用 0 秒')
                clock.now = 12.75
                tick = tk.BooleanVar(root)
                root.after(100, tick.set, True)
                root.wait_variable(tick)
                assert app.footer_status.get().endswith('已用 2 秒')
                app.stop_task()
                assert app.footer_status.get().startswith('正在停止')
                assert app.footer_status.get().endswith('已用 2 秒')
            finally:
                release.set()
                wait_for_load(app)
            completed = assert_finished('全频道搜索已停止')
            assert completed.endswith('用时 2.75 秒'), completed
            clock.now += 10
            app.render_footer_status()
            assert app.footer_status.get() == completed

        with patch('analyze_source_gui.search_channel', return_value=({'list': []}, None)):
            app.search_all.invoke()
            wait_for_load(app)
        assert_finished('全频道搜索完成')

        def fail():
            raise RuntimeError('fixture failure')

        app.start_job('analysis', '正在分析…', fail)
        wait_for_load(app)
        assert_finished('任务失败 · fixture failure')
        app.status.set('就绪')
        assert app.footer_status.get() == '就绪'
        assert int(app.status_label.cget('wraplength')) > 0
        assert not callback_errors, callback_errors
    finally:
        app.close()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        probe(Path(directory))
    print('PASS: source load, channel analysis, searches, live elapsed, cancellation and failure footer timing')
