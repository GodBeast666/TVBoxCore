"""Offline Tk benchmark and regression for cached list refresh and card commands."""
import argparse
import json
from pathlib import Path
from statistics import median
import tempfile
import time
import tkinter as tk
from types import SimpleNamespace
from unittest.mock import patch

from analyze_source_gui import AnalyzerWindow


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('output', type=Path)
    parser.add_argument('--verify', action='store_true')
    args = parser.parse_args()
    root = tk.Tk()
    root.withdraw()
    results = {}
    with tempfile.TemporaryDirectory() as tmp:
        app = AnalyzerWindow(root, Path(tmp)/'settings.json')
        channel = SimpleNamespace(direct_kind=None, name='fixture', site={})
        with patch.object(app, 'chosen_channel', return_value=channel) as selected, patch.object(app, 'play_item') as play:
            for size in (18, 120):
                rows = [dict(vod_id=str(i+1), vod_name=f'影片 {i+1}', vod_remarks='高清') for i in range(size)]
                measurements = {}
                for _ in range(5):
                    app.clear_result()
                    root.update_idletasks()
                    for case, group in (('first','上次首页'), ('same','首页'), ('one','首页')):
                        items = [dict(item) for item in rows]
                        if case == 'one':
                            items[-1].update(vod_id='changed', vod_name='换片')
                        start = time.perf_counter()
                        app.add_content(group, ({'list':items}, None))
                        button = app.card_buttons[0][0]
                        assert not button.instate(('disabled',))
                        button.invoke()
                        click = (time.perf_counter()-start)*1000
                        play.assert_called_with(items[0], '原生 DLL')
                        deadline = time.monotonic() + 5
                        while app.card_batch_job is not None:
                            root.update()
                            assert time.monotonic() < deadline
                        root.update_idletasks()
                        assert len(app.card_buttons) == size
                        painted = (time.perf_counter()-start)*1000
                        measurements.setdefault(case, []).append((click, painted))
                        if case == 'first':
                            original = [row[0] for row in app.card_buttons]
                            app.media_canvas.configure(scrollregion=(0,0,600,5000))
                            app.media_canvas.yview_moveto(.4)
                            position = app.media_canvas.yview()[0]
                        elif args.verify:
                            assert app.media_canvas.yview()[0] == position
                            assert [row[0] for row in app.card_buttons[:-1]] == original[:-1]
                            app.card_buttons[-1][0].invoke()
                            play.assert_called_with(items[-1], '原生 DLL')
                results[size] = {key:[round(median(col),2) for col in zip(*samples)] for key,samples in measurements.items()}
            app.clear_result()
            app.add_content('首页', ({'list':rows}, None))
            assert 0 < len(app.card_buttons) < len(rows)
            original = [row[0] for row in app.card_buttons]
            selected.return_value = SimpleNamespace(direct_kind=None, name='another', site={})
            app.clear_result()
            app.jvm.set(True)
            app.add_content('首页', (None, {'list':[{'vod_id':'new','vod_name':'同名'}]}))
            app.card_buttons[0][0].invoke()
            play.assert_called_with({'vod_id':'new','vod_name':'同名'}, '参考侧')
            root.update()
            assert app.card_batch_job is None and len(app.card_buttons) == 1
            assert all(not widget.winfo_exists() for widget in original)
        app.close()
    args.output.write_text(json.dumps(results,indent=2),encoding='utf8')
    print(results)


if __name__ == '__main__':
    main()
