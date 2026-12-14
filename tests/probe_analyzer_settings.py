"""Exercise the desktop settings dialog and restore the selection in a fresh process."""

import hashlib
import json
import subprocess
import sys
import tempfile
import time
import tkinter as tk
from pathlib import Path

import analyze_source_gui as gui
from source_analyzer_settings import DEFAULT_CACHE_DIR, read_settings


def wait_for(root, predicate, timeout=20):
    deadline = time.monotonic() + timeout
    while not predicate():
        root.update()
        if time.monotonic() > deadline:
            raise AssertionError('Timed out waiting for desktop analyzer')
        time.sleep(.015)


def edit_field_dialog(app, values, button):
    app.edit_options()
    dialog = next(child for child in app.root.winfo_children() if isinstance(child, tk.Toplevel))
    dialog.withdraw()
    outer, = dialog.winfo_children()
    notebook = outer.children['parameters']
    assert [notebook.tab(tab, 'text') for tab in notebook.tabs()] == ['常用', '调用参数', 'JVM 对照']
    assert dialog.winfo_reqheight() < 420, dialog.winfo_reqheight()
    fields = {key: widget for panel in notebook.winfo_children() for key, widget in panel.children.items()}
    for key, _, kind in gui.FIELDS:
        if key in values:
            widget = fields[key]
            start = '1.0' if kind == 'multiline' else 0
            widget.delete(start, 'end')
            widget.insert(start, values[key])
    buttons = outer.children['actions']
    next(item for item in buttons.winfo_children() if item.cget('text') == button).invoke()


def probe_fallback_preview():
    from types import SimpleNamespace
    from unittest.mock import patch

    root = tk.Tk()
    root.withdraw()
    with tempfile.TemporaryDirectory() as temp:
        app = gui.AnalyzerWindow(root, Path(temp) / 'settings.json')
        channel = SimpleNamespace(direct_kind=None, name='备用目录夹具')
        args = SimpleNamespace(cache_dir=Path(temp), jvm_only=False)
        old = {'list': [{'vod_id': '1', 'vod_name': '旧影片'}]}
        fresh = {'list': [{'vod_id': '2', 'vod_name': '新影片'}]}
        with patch.object(app, 'chosen_channel', return_value=channel), \
                patch.object(app, 'arguments', return_value=args), patch.object(app, 'start_job'):
            app.run_channel()
            app.add_content('备用目录', (old, None))
            key = app.home_preview_key
            saved = app.home_previews[key]
            started = time.perf_counter()
            app.run_channel()
            root.update_idletasks()
            elapsed = (time.perf_counter() - started) * 1000
            assert app.content_group.get() == '上次备用目录'
            app.post('error', '模拟刷新失败')
            wait_for(root, lambda: '模拟刷新失败' in app.status.get())
            app.run_channel()
            assert app.content_group.get() == '上次备用目录' and app.home_previews[key] == saved
            app.add_content('备用目录', (fresh, None))
            assert app.content_group.get() == '备用目录' and '上次备用目录' not in app.content_documents
            assert app.home_previews[key][2] == fresh
            app.add_content('首页', (old, None))
            app.add_content('备用目录', (fresh, None))
            assert app.home_previews[key][1] == '首页'
            app.home_previews[key] = (time.monotonic() - gui.PREVIEW_TTL, '首页', old)
            app.run_channel()
            assert key not in app.home_previews and not app.content_group.get()
            app.add_content('备用目录', (fresh, None))
            args.jvm_only = True
            app.run_channel()
            assert app.home_preview_key is None and not app.content_group.get()
            args.jvm_only = False
            args.cache_dir = None
            app.run_channel()
            assert app.home_preview_key is None and not app.content_group.get()
        app.close()
        print(f'PASS: fallback preview, refresh failure, replacement, priority, expiry and isolation ({elapsed:.1f} ms)')


def probe_early_playback():
    from threading import Event
    from types import SimpleNamespace
    from unittest.mock import patch

    root = tk.Tk()
    root.withdraw()
    with tempfile.TemporaryDirectory() as temp:
        app = gui.AnalyzerWindow(root, Path(temp) / 'settings.json')
        channel = SimpleNamespace(direct_kind=None, name='测试频道', site={})
        item = {'vod_id': 'fixture', 'vod_name': '测试影片'}
        with patch.object(app, 'chosen_channel', return_value=channel), \
                patch.object(app, 'arguments', return_value=SimpleNamespace()), \
                patch.object(gui, 'locate_potplayer', return_value='fixture'):
            for first in ('analysis', 'playback'):
                gates = {kind: Event() for kind in ('analysis', 'playback')}
                started = Event()

                detail = {**item, 'vod_play_from': 'fixture', 'vod_play_url': 'episode$fixture-id'}

                def play(*args, **kwargs):
                    assert args[3] == (detail if first == 'playback' else item)
                    started.set()
                    assert gates['playback'].wait(10)

                def analyze():
                    assert gates['analysis'].wait(10)
                    raise ValueError('fixture refresh failure')

                with patch.object(gui, 'run_playback', play):
                    app.add_content('上次首页', ({'list': [item]}, None))
                    if first == 'playback':
                        app.add_content('详情', ({'list': [detail]}, None))
                    app.start_job('analysis', '刷新中', analyze)
                    button = app.card_buttons[0][0]
                    assert not button.instate(('disabled',))
                    t = time.perf_counter()
                    button.invoke()
                    assert started.wait(2) and button.instate(('disabled',))
                    ms = (time.perf_counter() - t) * 1000
                    gates[first].set()
                    wait_for(root, lambda: first not in app.active_jobs)
                    assert app.running
                    for gate in gates.values():
                        gate.set()
                    wait_for(root, lambda: not app.running)
                    print(f'PASS: card click to playback worker {ms:.1f} ms, {first} finished first')
        app.close()


def run_window(work, jar, stage):
    root = tk.Tk()
    root.withdraw()
    settings = work / 'settings.json'
    source = work / 'subscription.json'
    app = gui.AnalyzerWindow(root, settings)
    values = {key: f'示例-{key}' for key, _, _ in gui.FIELDS}
    values.update(cache_dir=str(work / '自定义 缓存'), dll=str(gui.DEFAULT_DLL), jar=str(jar),
                  class_name='ContractSpider', page='2', extend='{"类型":"电影"}',
                  category='12\n34', timeout='20')
    if stage == 'save':
        assert app.options['cache_dir'] == str(DEFAULT_CACHE_DIR)
        app.restore_source(str(source))
        wait_for(root, lambda: not app.running)
        app.channel_tree.selection_set('site-1')
        root.update()
        assert app.chosen_channel().key == 'selected'
        edit_field_dialog(app, values, '应用')
        edit_field_dialog(app, {'cache_dir': str(work / '取消')}, '取消')
        app.jvm.set(False)
        app.filter.set('夹具')
        app.keyword.set('搜索测试')
        wait_for(root, lambda: read_settings(settings)['keyword'] == '搜索测试')
        app.keyword.set('最后一次输入')
    else:
        assert app.options == values and app.source.get() == str(source)
        assert app.keyword.get() == '最后一次输入' and app.filter.get() == '夹具'
        assert not app.jvm.get() and not app.arguments(app.options).jvm_trace
        app.restore_source()
        wait_for(root, lambda: not app.running)
        assert app.channel_tree.selection() == ('site-0',) and app.chosen_channel().key == 'selected'
        output = work / 'report'
        gui.default_output = lambda: output
        first_start = time.perf_counter()
        app.run_channel()
        wait_for(root, lambda: app.content_group.get() == '首页推荐', timeout=60)
        root.update_idletasks()
        first_ms = (time.perf_counter() - first_start) * 1000
        wait_for(root, lambda: not app.running, timeout=60)
        report = json.loads((output / 'report.json').read_text(encoding='utf-8'))
        assert report['阶段'][0]['DLL']['状态'] == '通过', report
        assert [app.notebook.tab(tab, 'text') for tab in app.notebook.tabs()] == ['频道内容', '阶段对照', '完整报告']
        assert app.settings.master is root.children['header_actions'] and app.settings.cget('text') == '⚙'
        assert not any(row['方法'] == 'searchContent' for row in report['阶段'])
        assert app.content_group.get() == '首页推荐'
        cards = app.media_grid.winfo_children()
        assert any(label.cget('text') == 'Fixture' for card in cards for label in card.winfo_children())
        search_output = work / 'search-report'
        gui.default_output = lambda: search_output
        app.search.invoke()
        wait_for(root, lambda: not app.running, timeout=60)
        search = json.loads((search_output / 'report.json').read_text(encoding='utf-8'))
        assert [row['方法'] for row in search['阶段']] == ['load_config / __warm__', 'searchContent']
        assert app.content_group.get() == '搜索结果' and '首页推荐' in app.content_documents
        preview_output = work / 'preview-report'
        gui.default_output = lambda: preview_output
        app.jvm.set(True)
        assert app.arguments(app.options).jvm_trace
        from threading import Event
        from unittest.mock import patch

        reference_started = Event()
        release_reference = Event()

        def delayed_reference(*args):
            reference_started.set()
            if not release_reference.wait(20):
                raise AssertionError('Reference was not released')
            return None, {'状态': '未执行'}

        with patch('analyze_source.start_reference', delayed_reference):
            repeat_start = time.perf_counter()
            app.run_channel()
            root.update_idletasks()
            repeat_ms = (time.perf_counter() - repeat_start) * 1000
            try:
                assert app.content_group.get() == '上次首页'
                wait_for(root, lambda: reference_started.is_set() and app.content_group.get() == '首页推荐')
                assert app.running and not preview_output.exists()
                assert '上次首页' not in app.content_documents
            finally:
                release_reference.set()
                wait_for(root, lambda: not app.running, timeout=60)
        preview = json.loads((preview_output / 'report.json').read_text(encoding='utf-8'))
        assert [row['方法'] for row in preview['阶段']].count('homeContent') == 1
        assert (preview_output / 'dex-inventory.json').is_file()
        print(f'Fixture click-to-content: first={first_ms:.0f} ms, cached reopen={repeat_ms:.0f} ms')
        app.jvm.set(False)
        digest = hashlib.sha256(jar.read_bytes()).hexdigest()
        package = Path(values['cache_dir']) / digest
        assert Path(report['载体']['本地缓存路径']) == package / (digest + '.jar')
        assert (package / 'classes.dex').is_file() and (package / 'index-v2.idx').is_file()
        first = app.stage_tree.get_children()[0]
        assert ' ms' in app.stage_tree.set(first, 'dll') and app.stage_tree.set(first, 'speed') == '—'
        for dll, reference, expected in ((0, 12, 'DLL快 12 ms'), (8, 3, '参考侧快 5 ms'), (0, 0, '持平')):
            app.add_stage({'阶段': '测速检查', '方法': 'probe', '差分': '一致',
                           'DLL': {'状态': 'JSON', '耗时 ms': dll}, 'JVM': {'状态': 'JSON', '耗时 ms': reference}})
            assert app.stage_tree.set(app.stage_tree.get_children()[-1], 'speed') == expected

        cache_dir = package.parent
        retained = cache_dir / 'keep.txt'
        retained.write_text('keep', encoding='utf-8')
        index = cache_dir / 'http' / (digest + '.json')
        index.parent.mkdir(exist_ok=True)
        index.write_text('{}', encoding='utf-8')
        gui.messagebox.askokcancel = lambda *args, **kwargs: True
        app.clear_cache_button.invoke()
        wait_for(root, lambda: not app.running)
        assert not package.exists() and not index.exists()
        assert retained.is_file() and settings.is_file() and (output / 'report.json').is_file()
        assert app.status.get().startswith('已清理'), app.status.get()
    app.close()


if __name__ == '__main__':
    if sys.argv[1:] == ['--early-playback']:
        probe_early_playback()
        sys.exit(0)
    if sys.argv[1:] == ['--fallback-preview']:
        probe_fallback_preview()
        sys.exit(0)
    jar = Path(sys.argv[1]).resolve()
    if len(sys.argv) == 4:
        run_window(Path(sys.argv[2]), jar, sys.argv[3])
    else:
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp)
            sites = [dict(key=key, name='夹具' + key, type=3, api='csp_ContractSpider')
                     for key in ('other', 'selected')]
            for stage in ('save', 'restore'):
                (work / 'subscription.json').write_text(json.dumps(dict(sites=sites, spider=str(jar))), encoding='utf-8')
                subprocess.run([sys.executable, __file__, str(jar), str(work), stage], check=True, timeout=80)
                sites.reverse()
        print('PASS: settings, JVM comparison toggle, native preview before reference, channel cards, '
              'manual search, elapsed comparisons and scoped cache cleanup')
