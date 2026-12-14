"""Measure channel worker publication -> Tk card readiness, without network variance."""
import argparse
import json
from pathlib import Path
import tempfile
import threading
import time
import tkinter as tk
from unittest.mock import patch

from analyze_source_gui import AnalyzerWindow
from source_cancellation import AnalysisCancelled
from source_inventory import Channel


def run():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    opts = parser.parse_args()
    root = tk.Tk()
    root.withdraw()
    timings = []
    with tempfile.TemporaryDirectory() as tmp:
        app = AnalyzerWindow(root, Path(tmp) / 'settings.json')
        ch = Channel((), '', dict(key='fixture', type=3, name='fixture', api='csp_Fixture'), '')
        app.channels = [ch]
        app.source.set('fixture'); app.loaded_source = 'fixture'
        doc = {'list': [dict(vod_id=str(i+1), vod_name=str(i+1)) for i in range(18)]}
        add = app.add_content
        def observe(label, docs):
            add(label, docs)
            assert any(not button.instate(('disabled',)) for button, _, _ in app.card_buttons)
            timings.append(round((time.perf_counter()-sent)*1000, 2))
            arrived.set()
        with patch.object(app, 'chosen_channel', return_value=ch), patch.object(app, 'add_content', observe):
            for delay in (.003,.029,.053,.077,.014,.042,.065,.09)*2:
                arrived = threading.Event()
                app.clear_result()
                def work():
                    nonlocal sent
                    time.sleep(delay)
                    sent = time.perf_counter()
                    app.post('content', ('首页', (doc, None)))
                    if not arrived.wait(3):
                        raise TimeoutError('card not delivered')
                    raise AnalysisCancelled()
                sent = 0
                app.start_job('analysis', 'fixture', work)
                deadline=time.monotonic()+5
                while app.running:
                    root.update(); time.sleep(.001)
                    assert time.monotonic()<deadline
                assert arrived.is_set()
        app.close()
    opts.output.write_text(json.dumps(timings),'utf8')
    import statistics
    print('samples',len(timings),'median_ms',statistics.median(timings),'max_ms',max(timings))

if __name__ == '__main__':
    run()
