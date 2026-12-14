"""Private fallback must have the main identity, no debug output, and no late publication."""
import json
import os
import tempfile
import threading
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

import analyze_source as core


def run(folder, mode):
    ready, done = threading.Event(), threading.Event()
    ready.set()
    cookies = [{'name': 'fixture', 'value': 'test-only', 'domain': 'fixture.invalid'}]
    published, catalog, calls = [], [], []
    class Session:
        def __init__(self, command, stderr, *, cwd, check_cancel):
            assert stderr == Path(os.devnull)
            self.closed = False
        def close(self):
            self.closed = True
        def call(self, method, args, timeout):
            assert not self.closed
            calls.append(method)
            if method == '__warm__':
                assert args[4:6] == ['off', '0'] and args[6]['cloud_cookies'] is cookies
                return True, ''
            assert method == 'searchContent'
            if mode == 'error':
                return False, 'private provider details'
            if mode == 'stop':
                done.set()
            return True, json.dumps({'list':[{'vod_id':'1','vod_name':'title'}]})
    args = SimpleNamespace(cache_dir=folder, dll=folder/'test.dll', timeout=2)
    with patch.object(core, 'Session', Session):
        core.preview_slow_home(args, folder, Path('python'), {}, '', cookies, lambda:None, done, ready,
                               catalog, threading.Lock(), lambda *event:published.append(event))
    assert calls == ['__warm__','searchContent']
    assert len(catalog)==len(published)==(1 if mode == 'success' else 0)
    assert not list(folder.iterdir())

if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        for mode in ('success','error','stop'):
            run(Path(tmp), mode)
            print('PASS private preview',mode)
