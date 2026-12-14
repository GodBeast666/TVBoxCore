"""Exercise real CMS search-to-playback routing with a delayed local channel."""
import json
import tempfile
import threading
import time
import tkinter as tk
from collections import Counter
from functools import partial
from http.server import ThreadingHTTPServer
from pathlib import Path
from tkinter import ttk
from unittest.mock import patch
from urllib.parse import parse_qs, urlsplit

import analyze_source as core
import analyze_source_gui as gui
from audit_muted_potplayer import muted_playback
from probe_local_player_startup import LocalOrigin, make_clip
from source_inventory import Channel


def descendants(widget):
    for child in widget.winfo_children():
        yield child
        yield from descendants(child)


def main():
    release = threading.Event()
    media = Counter()
    class Handler(LocalOrigin):
        def do_GET(self):
            path = urlsplit(self.path)
            media[path.path] += 1
            self.path = '/' + path.path.rsplit('/', 1)[-1]
            super().do_GET()

    def search_fixture(channel, options, check):
        if channel.key == 'slow':
            if not release.wait(20):
                raise TimeoutError('slow fixture was not released')
        check()
        episodes = '#'.join(f'第{i}集${base}/{channel.key}/{i}/entry.m3u8' for i in (1, 2))
        item = dict(vod_id='1', vod_name=options.keyword, vod_play_from='fixture', vod_play_url=episodes)
        return ({'list': [item]}, None), ''

    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        make_clip(folder)
        with ThreadingHTTPServer(('127.0.0.1',0),partial(Handler,directory=tmp)) as server:
            server.segment_delay = 0
            base = f'http://127.0.0.1:{server.server_port}'
            threading.Thread(target=server.serve_forever, daemon=True).start()
            root = tk.Tk()
            root.withdraw()
            app = gui.AnalyzerWindow(root,folder/'settings.json')
            app.loaded_source = 'fixture'
            app.source.set('fixture')
            app.cloud_reuse.set(False)
            app.jvm.set(False)
            app.options.update(workers='3', cache_dir=str(folder/'cache'))
            app.channels = [Channel((),base,dict(key=k,name=k,type=1,api=str(folder/'fixture.json')),'',direct_kind='CMS') for k in ('a','b','slow')]
            app.keyword.set('同名')
            app.refresh_actions()
            metrics = {}
            local = threading.local()
            def capture(*args,**kwargs):
                local.relay = relay_class(*args,**kwargs)
                return local.relay
            def launch(exe,url):
                outcome, timing = muted_playback(local.relay,url,{},app.check_cancel,registered=True)
                metrics.update(outcome=outcome,timing=timing)
            def wait(test, timeout):
                deadline = time.monotonic()+timeout
                while not test():
                    root.update()
                    if test():
                        break
                    if not app.running or time.monotonic()>deadline:
                        raise AssertionError((app.status.get(),app.source_search_summary.get(),list(app.active_jobs),app.source_search_errors))
                    time.sleep(.008)
            relay_class = core.PlaybackRelay
            try:
                with patch.object(gui,'search_channel',search_fixture), patch.object(app,'can_search_channel',return_value=True), patch.object(core,'PlaybackRelay',capture), patch.object(core,'launch_potplayer',launch):
                    app.refresh_actions()
                    app.search_all.invoke()
                    wait(lambda:len(app.source_search_items)>=2,12)
                    row = next(r for r,(ch,_,_) in app.source_search_items.items() if ch.key=='b')
                    app.source_search_tree.selection_set(row)
                    app.refresh_source_search_play()
                    assert not app.source_search_play.instate(('disabled',))
                    app.source_search_play.invoke()
                    wait(lambda:app.episode_dialog is not None,12)
                    dialog = app.episode_dialog
                    dialog.withdraw()
                    release.set()
                    wait(lambda:'source_search_done' not in app.active_jobs,8)
                    assert app.episode_dialog is dialog and dialog.winfo_exists()
                    controls = list(descendants(dialog))
                    tree = next(w for w in controls if isinstance(w,ttk.Treeview))
                    tree.selection_set('1')
                    next(w for w in controls if isinstance(w,ttk.Button) and w.cget('text')=='PotPlayer 播放').invoke()
                    wait(lambda:not app.running,110)
                    assert metrics.get('outcome')=='muted_playback_verified', (app.status.get(),metrics)
                    assert media and all(path.startswith('/b/2/') for path in media) and any(p.endswith('.ts') for p in media)
                    assert app.source_search_counts[:3] == (3,3,3)
                    metrics.update(requests=dict(media),search_results=3,episode_dialog_survived=True,search_backend="fixture")
                    Path('build/source-analysis/search-muted-end-to-end.json').write_text(json.dumps(metrics,indent=2),'utf8')
                    print(metrics)
            finally:
                release.set()
                app.close()
                server.shutdown()


if __name__=='__main__':
    main()
