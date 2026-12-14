"""Time a real pinned GUI card click during native refresh, on an invisible desktop."""
import argparse
import json
import re
from pathlib import Path
import tempfile
import threading
import time
import tkinter as tk
from unittest.mock import patch

import analyze_source as core
import analyze_source_gui as gui
from audit_analyzer_playback import match_pin, pin_scope, read_pin
from audit_muted_potplayer import muted_playback


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('channel')
    parser.add_argument('pin', type=Path)
    parser.add_argument('output', type=Path)
    opts = parser.parse_args()
    root = tk.Tk()
    root.withdraw()
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        settings = json.loads(Path('source-analyzer-settings.json').read_text('utf8'))
        settings.update(filter='', jvm=False, tvb_core=True, cache_enabled=True, cloud_reuse=False)
        (work/'settings.json').write_text(json.dumps(settings), encoding='utf8')
        app = gui.AnalyzerWindow(root, work/'settings.json')
        elapsed = lambda: round((time.perf_counter() - start) * 1000)
        def wait(predicate, limit):
            end = time.monotonic() + limit
            while not predicate():
                root.update()
                if time.monotonic() > end:
                    raise TimeoutError('GUI audit timeout')
                time.sleep(.01)
        app.restore_source(settings['source'])
        wait(lambda: not app.running, 120)
        i, channel = next((i,c) for i,c in enumerate(app.channels) if opts.channel in c.name)
        app.channel_tree.selection_set(f'site-{i}')
        app.channel_selected()
        pin = read_pin(opts.pin, pin_scope(channel, settings['source']))
        item = {'vod_id': pin['item_id'], 'vod_name': '已固定样本'}
        key = (id(channel), tuple(sorted(app.options.items())))
        app.home_previews[key] = (time.monotonic(), '备用目录', {'list':[item]})
        row = {'origin':'seeded preview of pinned real item', 'phases_ms':{}}
        real_run = gui.run_playback
        def run(*args, **kwargs):
            row['worker_ms'] = elapsed()
            try:
                return real_run(*args, **kwargs)
            except Exception as e:
                row['error_type'] = type(e).__name__
                raise
        relay_class = core.PlaybackRelay
        local = threading.local()
        original_call = core.Probe.call
        def timed_call(probe, method, args, **kwargs):
            if method != 'detailContent' or not hasattr(local, 'relay'):
                return original_call(probe, method, args, **kwargs)
            offset = probe.offset
            stage, document = original_call(probe, method, args, **kwargs)
            trace = {'duration_ms': stage.get('耗时 ms'), 'state': stage['状态'], 'http': [], 'transport_errors': []}
            if probe.log and probe.log.is_file():
                with probe.log.open('rb') as log:
                    log.seek(offset)
                    for line in log:
                        if m := re.search(rb'OkHttp (GET|POST) endpoint=(\S*) .*? status=(\d+) response_bytes=(\d+).*? elapsed_ms=(\d+)', line):
                            trace['http'].append(dict(method=m[1].decode(), endpoint_id=core.digest(m[2].decode(errors='replace')),
                                                      status=int(m[3]), size=int(m[4]), ms=int(m[5])))
                        if m := re.search(rb'WinHTTP transport error=(\d+) phase=(send|headers) elapsed_ms=([\d.]+)', line):
                            trace['transport_errors'].append(dict(code=int(m[1]), phase=m[2].decode(), ms=float(m[3])))
            row['detail'] = trace
            return stage, document
        def capture(*args, **kwargs):
            local.relay = relay_class(*args, **kwargs)
            return local.relay
        def launch(exe, url):
            row['handoff_ms'] = elapsed()
            outcome, metrics = muted_playback(local.relay, url, {}, app.check_cancel, registered=True)
            row.update(outcome=outcome, metrics=metrics)
            if 'first_clock_after_launch_ms' in metrics:
                row['click_to_first_clock_ms'] = row['handoff_ms'] + metrics['first_clock_after_launch_ms']
        post = app.post
        def track(event, data):
            if event == 'phase':
                row['phases_ms'][data] = elapsed()
            post(event, data)
        try:
            with patch.object(core.Probe,'call',timed_call), patch.object(gui,'default_output',return_value=work/'analysis'), patch.object(core,'PlaybackRelay',capture), patch.object(core,'launch_potplayer',launch), patch.object(gui,'run_playback',run), patch.object(app,'post',track), patch.object(app,'show_episodes',lambda title,eps,q:q.put(match_pin(pin,eps,{}))):
                app.run_channel()
                button = app.card_buttons[0][0]
                assert 'analysis' in app.active_jobs and not button.instate(('disabled',))
                start=time.perf_counter()
                button.invoke()
                assert 'playback' in app.active_jobs
                wait(lambda:'playback' not in app.active_jobs,180)
                row['analysis_still_running'] = 'analysis' in app.active_jobs
                if app.running:
                    app.stop_task()
                    wait(lambda:not app.running,60)
        finally:
            opts.output.write_text(json.dumps(row,ensure_ascii=False,indent=2),encoding='utf8')
            app.close()
        print(json.dumps(row,ensure_ascii=True))
        return 0 if row.get('outcome')=='muted_playback_verified' else 1


if __name__ == '__main__':
    raise SystemExit(main())
