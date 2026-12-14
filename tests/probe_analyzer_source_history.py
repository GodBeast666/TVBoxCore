"""Windows Tk regression for the analyzer's source picker, with no network or DLL."""

import json
import subprocess
import sys
import tempfile
import time
import tkinter as tk
from pathlib import Path
from unittest.mock import patch

from analyze_source_gui import AnalyzerWindow
from source_analyzer_settings import read_settings, read_source_history


def wait_for_load(app):
    deadline = time.monotonic() + 5
    while app.running and time.monotonic() < deadline:
        app.root.update()
        time.sleep(0.01)
    assert not app.running, app.status.get()


def click_row(app, index, column):
    tree = app.history_tree
    row = tree.get_children()[index]
    tree.see(row)
    app.root.update()
    x, y, width, height = tree.bbox(row, column)
    assert width > 0 and height > 0
    x, y = x + width // 2, y + height // 2
    assert app.root.winfo_containing(tree.winfo_rootx() + x, tree.winfo_rooty() + y) == tree
    tree.event_generate('<Button-1>', x=x, y=y)
    app.root.update()


def probe(work):
    settings = work / 'settings.json'
    source_file = work / 'source.json'
    source_file.write_text(json.dumps({'sites': [{'key': 'test', 'api': 'csp_Test', 'type': 3}]}), encoding='utf-8')
    source = str(source_file)
    draft = 'https://example.invalid/source.json?token=one&mode=two'
    assert read_source_history({'loaded_source': f' {source} '}) == [source]
    assert read_source_history({'source': draft}) == []
    assert read_source_history({'source_history': [], 'loaded_source': source}) == []
    assert read_source_history({'source_history': [source, f' {source}', None, '', draft]}) == [source, draft]

    root = tk.Tk()
    app = AnalyzerWindow(root, settings)
    root.geometry('900x600')
    root.update()
    try:
        app.history_button.invoke()
        root.update()
        assert app.history_empty.winfo_ismapped()
        assert app.history_save.instate(('disabled',))

        app.source.set(source)
        app.load.invoke()
        wait_for_load(app)
        assert not app.history_menu.winfo_ismapped()
        assert app.loaded_source == source and len(app.channels) == 1
        assert read_settings(settings)['source_history'] == [source]

        app.source.set(draft)
        app.history_button.invoke()
        app.history_save.invoke()
        root.update()
        assert read_settings(settings)['source_history'] == [draft, source]
        app.source.set(f'  {source}  ')
        with patch.object(app, 'save_settings') as save_settings:
            app.history_save.invoke()
            save_settings.assert_not_called()
        assert read_settings(settings)['source_history'] == [draft, source]

        click_row(app, 0, 'address')
        assert app.source.get() == draft
        assert not app.running and not app.history_menu.winfo_ismapped()
        app.source.set(source)
        app.load.invoke()
        wait_for_load(app)
        assert read_settings(settings)['source_history'] == [draft, source]

        app.history_button.invoke()
        click_row(app, 0, 'remove')
        assert app.source.get() == source and read_settings(settings)['source_history'] == [source]
        click_row(app, 0, 'remove')
        assert app.loaded_source == source and len(app.channels) == 1
        assert app.source.get() == source and not app.running
        stored = read_settings(settings)
        assert stored['source_history'] == [] and stored['loaded_source'] == '' and stored['source'] == ''
        assert app.history_empty.winfo_ismapped()
    finally:
        app.close()

    subprocess.run([sys.executable, '-B', __file__, str(work)], check=True, timeout=20)


def probe_restart(work):
    settings = work / 'settings.json'
    root = tk.Tk()
    app = AnalyzerWindow(root, settings)
    try:
        app.restore_source()
        assert not app.running and app.source.get() == '' and app.source_history == []

        app.source.set(str(work / 'missing.json'))
        app.load.invoke()
        wait_for_load(app)
        assert not app.channels and app.notes
        assert read_settings(settings)['source_history'] == []
    finally:
        app.close()


if __name__ == '__main__':
    if len(sys.argv) == 2:
        probe_restart(Path(sys.argv[1]))
    else:
        with tempfile.TemporaryDirectory() as directory:
            probe(Path(directory))
        print('PASS: source picker, automatic and manual history, deduplication, deletion and restart')
