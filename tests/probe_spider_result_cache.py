"""Exercise the public DLL using a DEX built from fixtures/FieldLoopSpider.java."""

import ctypes
import json
import sys
import time
from pathlib import Path

from source_probe_runtime import NativeEngine


def main():
    dll, jar = (Path(arg).resolve(strict=True) for arg in sys.argv[1:])
    engine = NativeEngine(dll)
    site = dict(key='probe', name='counter', type=3, api='csp_FieldLoopSpider')
    config = json.dumps(dict(spider=str(jar), sites=[site, site | {'key': 'second'}])).encode()
    library = ctypes.CDLL(str(dll))
    library.tvbox_action.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
    library.tvbox_action.restype = ctypes.c_char_p
    library.tvbox_search_batch.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p]
    library.tvbox_search_batch.restype = ctypes.c_char_p

    def search(word=b'test', page=b'1', quick=0, source=b'probe'):
        text = engine.functions['searchContent'](engine.handle, source, word, quick, page)
        return json.loads(text)['count']

    def ttl(ms):
        assert engine.option(engine.handle, b'result_cache_ttl_ms', str(ms).encode()) == 0

    try:
        assert engine.load(engine.handle, config) == 0
        assert search() == search() == 1
        assert search(source=b'second') == 1
        batch = library.tvbox_search_batch(engine.handle, b'["probe","second"]', b'test', 0, b'1')
        assert [json.loads(row['data'])['count'] for row in json.loads(batch)] == [1, 1]
        assert search(page=b'2') == 2 and search(quick=1) == 3 and search() == 1
        assert search(b'empty') != search(b'empty') and search(b'error') != search(b'error')
        assert library.tvbox_action(engine.handle, b'probe', b'refresh') is not None
        assert search() > 3 and search(source=b'second') == 1
        ttl(0)
        assert search() != search()
        ttl(150)
        original = search()
        assert original == search()
        time.sleep(0.25)
        assert search() != original
        ttl(60000)
        first = search()
        for n in range(64):
            search(str(n).encode())
        assert search() != first
        assert engine.load(engine.handle, config) == 0 and search() == 1
        for mode, expected in [('recoverHome', [1, 2, 2]), ('classesOnly', [1, 1, 1])]:
            config = json.dumps(dict(spider=str(jar), sites=[site | {'ext': mode}])).encode()
            assert engine.load(engine.handle, config) == 0
            replies = [json.loads(engine.functions['homeContent'](engine.handle, b'probe', 1)) for _ in range(3)]
            calls = [reply['calls'] for reply in replies]
            print(mode, calls, flush=True)
            assert calls == expected, (mode, calls)
            if mode == 'recoverHome':
                assert replies[0]['list'] == [] and replies[1]['list'][0]['vod_id'] == 'recovered'
    finally:
        engine.close()
    print('Result-cache hit, source/page/quick isolation, batch, empty/error, action, disable, TTL, eviction and reload passed')


if __name__ == '__main__':
    main()
