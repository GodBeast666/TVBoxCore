"""Local regression for a burst of multi-channel search results and Stop."""
import argparse
import json
import tempfile
import time
import tkinter as tk
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import analyze_source_gui as gui


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('output', type=Path)
    parser.add_argument('--verify', action='store_true')
    args = parser.parse_args()
    root = tk.Tk()
    root.withdraw()
    results = {}
    with tempfile.TemporaryDirectory() as tmp:
        app = gui.AnalyzerWindow(root, Path(tmp)/'settings.json')
        app.loaded_source = 'fixture'
        app.source.set('fixture')
        app.channels = [SimpleNamespace(name=str(i), branch=('fixture',), direct_kind='') for i in range(50)]

        def search(channel, options, check):
            check()
            return ({'list':[{'vod_name':'同名', 'vod_id':f'{options.keyword}/{channel.name}/{i}'}
                             for i in range(20)]}, None), None

        with patch.object(gui, 'search_channel', search), patch.object(app, 'can_search_channel', return_value=True), \
                patch.object(app, 'source_search_arguments', side_effect=lambda: SimpleNamespace(workers=8)), \
                patch.object(app, 'play_item') as play:
            for keyword in ('first','stop','again'):
                app.keyword.set(keyword)
                app.refresh_actions()
                root.update_idletasks()
                begin = time.perf_counter()
                app.search_all.invoke()
                assert app.running
                last = time.perf_counter()
                gaps = []
                observed = {}
                def tick():
                    nonlocal last
                    now = time.perf_counter()
                    gaps.append((now-last)*1000)
                    last = now
                    if app.source_search_items:
                        key = next(iter(app.source_search_items))
                        if 'first_row_ms' not in observed:
                            observed['first_row_ms'] = round((now-begin)*1000,2)
                            app.source_search_tree.selection_set(key)
                        app.refresh_source_search_play()
                        if not app.source_search_play.instate(('disabled',)) and 'first_play_ms' not in observed:
                            app.source_search_play.invoke()
                            ch, item, side = app.source_search_items[key]
                            play.assert_called_with(item, side, channel=ch)
                            observed['first_play_ms'] = round((time.perf_counter()-begin)*1000,2)
                        if keyword=='stop' and 'at_stop' not in observed and app.running:
                            observed['at_stop'] = len(app.source_search_items)
                            app.stop.invoke()
                    if app.running:
                        root.after(1,tick)
                tick()
                while app.running:
                    root.update()
                    assert time.perf_counter()-begin < 10
                tick() if 'first_play_ms' not in observed else None
                observed.update(rows=len(app.source_search_items), max_gap_ms=round(max(gaps),2))
                if keyword=='stop':
                    observed['appended_after_stop'] = observed['rows']-observed.get('at_stop',observed['rows'])
                    if args.verify:
                        assert 0 < observed['at_stop'] < 1000 and observed['appended_after_stop']==0
                else:
                    assert observed['rows']==1000
                    for ch,item,_ in app.source_search_items.values():
                        assert item['vod_id'].startswith(f'{keyword}/{ch.name}/')
                results[keyword]=observed
                root.update()
        app.close()
    args.output.write_text(json.dumps(results,indent=2), encoding='utf8')
    print(results)


if __name__=='__main__':
    main()
