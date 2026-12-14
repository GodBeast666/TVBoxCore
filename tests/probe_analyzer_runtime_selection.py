"""Tk parser-mode regression using a native DEX fixture and a stub JVM session."""

import json
import sys
import tempfile
import tkinter as tk
from pathlib import Path
from unittest.mock import patch

from analyze_source_gui import AnalyzerWindow, DEFAULT_DLL, RUNTIME_REQUIRED
from probe_analyzer_source_history import wait_for_load
from source_analyzer_settings import read_settings


class ReferenceFixture:
    def call(self, method, _args):
        items = [{'vod_id': 'reference-id', 'vod_name': 'Reference result'}] if method == 'searchContent' else []
        return {'状态': 'JSON', '耗时 ms': 0}, {'list': items}


def probe(work, dll, jar):
    source = work / 'source.json'
    source.write_text(json.dumps({'spider': str(jar), 'sites': [
        {'key': 'fixture', 'name': 'Fixture', 'type': 3, 'api': 'csp_Cloud_quark'}]}), encoding='utf-8')
    settings = work / 'settings.json'
    settings.write_text('{"jvm": true}', encoding='utf-8')
    root = tk.Tk()
    app = AnalyzerWindow(root, settings)
    root.geometry('900x600')
    try:
        assert app.jvm.get() and app.tvb_core.get()  # Old comparison setting migrates to both enabled.
        assert app.jvm_check.cget('text') == 'JVM环境' and app.tvb_core_check.cget('text') == 'TVB-Core'
        app.options.update(dll=str(dll), cache_dir=str(work / 'cache'), timeout='3')
        app.cloud_reuse.set(False)
        app.source.set(str(source))
        app.load.invoke()
        wait_for_load(app)
        app.channel_tree.selection_set('site-0')
        root.update()
        assert app.chosen_channel() is not None
        for checkbox in (app.jvm_check, app.tvb_core_check):
            gap = app.run.winfo_rooty() - (checkbox.winfo_rooty() + checkbox.winfo_height())
            assert gap >= 12, gap
        assert app.tvb_core_check.winfo_rootx() + app.tvb_core_check.winfo_width() == (
            app.run.winfo_rootx() + app.run.winfo_width())
        assert app.run.winfo_rootx() + app.run.winfo_width() < root.winfo_rootx() + root.winfo_width()
        app.keyword.set('probe')

        def run_mode(mode, control, expected):
            output = work / mode
            with patch('analyze_source_gui.default_output', return_value=output):
                control.invoke()
                wait_for_load(app)
            assert app.output == output, app.status.get()
            warm = next(iter(app.stages.values()))
            assert (warm['DLL']['状态'], warm['JVM']['状态']) == expected, warm

        app.jvm_check.invoke()
        with patch('analyze_source.start_reference', side_effect=AssertionError('JVM should not start')):
            run_mode('native', app.run, ('通过', '未执行'))

        app.tvb_core_check.invoke()
        assert app.status.get() == RUNTIME_REQUIRED
        assert all(button.instate(('disabled',)) for button in (app.run, app.search, app.search_all))
        app.jvm_check.invoke()
        app.options['dll'] = str(work / 'missing.dll')

        with patch('analyze_source.start_reference', return_value=(ReferenceFixture(), {'状态': '通过'})) as ref:
            run_mode('jvm', app.search, ('未执行', '通过'))
            assert app.content_side.get() == '参考侧'
            app.search_all.invoke()
            wait_for_load(app)
            assert app.source_search_counts == (1, 1, 1, 0, 0)
            assert all(side == '参考侧' for _, _, side in app.source_search_items.values())
            assert ref.call_count == 2

            app.tvb_core_check.invoke()
            app.options['dll'] = str(dll)
            run_mode('compare', app.run, ('通过', '通过'))
            compare = json.loads((work / 'compare' / 'report.json').read_text(encoding='utf-8'))
            assert any(row['方法'] == 'homeContent' and row['DLL']['状态'] == row['JVM']['状态'] == 'JSON'
                       for row in compare['阶段'])

        row = next(iter(app.source_search_items))
        app.source_search_tree.selection_set(row)
        root.update()
        assert app.source_search_play.instate(('!disabled',))
        app.jvm_check.invoke()
        assert app.source_search_play.instate(('disabled',))
        with patch('analyze_source_gui.locate_potplayer') as locate:
            app.play_source_search_item(row)
            locate.assert_not_called()

        app.jvm_check.invoke()
        app.tvb_core_check.invoke()
    finally:
        app.close()
    persisted = read_settings(settings)
    assert persisted['jvm'] is True and persisted['tvb_core'] is False


if __name__ == '__main__':
    jar = Path(sys.argv[1]).resolve()
    dll = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else DEFAULT_DLL
    with tempfile.TemporaryDirectory() as directory:
        probe(Path(directory), dll, jar)
    print('PASS: native-only, JVM-only, comparison, legacy settings, disabled runtime and playback guard')
