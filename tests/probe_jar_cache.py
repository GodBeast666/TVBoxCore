"""Integration checks for shared JAR indices, fresh processes and subscription updates."""

import argparse
import concurrent.futures
import contextlib
import ctypes
import hashlib
import io
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading
import zipfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from source_probe_runtime import NativeEngine


def site(key='probe', **extra):
    return dict(name=key, type=3, key=key, api='csp_FieldLoopSpider', **extra)


@contextlib.contextmanager
def engine(dll, folder):
    e = NativeEngine(dll)
    try:
        for k, v in [('cache_dir', folder), ('log_file', folder / f'{os.getpid()}.log'), ('log_level', 'debug')]:
            assert e.option(e.handle, k.encode(), str(v).encode()) == 0
        yield e
    finally:
        e.option(e.handle, b'log_file', b'')
        e.close()


def load(e, spec, sites, ok=True):
    code = e.load(e.handle, json.dumps(dict(spider=str(spec), sites=sites)).encode())
    assert (code == 0) == ok, (code, e.error(e.handle))


def search(e, key):
    result = e.functions['searchContent'](e.handle, key.encode(), b'word', 0, b'1')
    assert json.loads(result)['count'] == 1


def marks(folder):
    return [m for file in folder.glob('*.log') for m in re.findall(r'JAR index (built|disk|memory) sha256=',
            file.read_text(encoding='utf-8', errors='replace'))]


def variant(data):
    buf = io.BytesIO(data)
    with zipfile.ZipFile(buf, 'a') as jar:
        jar.comment = b'new subscription version'
    return buf.getvalue()


def tests(args, folder):
    jar = folder / 'source.jar'
    original = args.jar.read_bytes()
    jar.write_bytes(original)
    spec = [sys.executable, str(Path(__file__).resolve()), str(args.dll), str(jar), '--child', str(folder)]
    def run_child():
        subprocess.run(spec, capture_output=True, check=True, timeout=45)
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        list(pool.map(lambda _: run_child(), range(4)))
    states = marks(folder)
    assert states.count('built') == 1 and states.count('disk') == 3 and states.count('memory') == 4, states
    print('Four processes: 1 build, 3 disk restores, 4 memory hits')
    digest = hashlib.sha256(original).hexdigest()
    idx = folder / digest / 'index-v2.idx'
    cached_jar = idx.parent / (digest + '.jar')
    dex = idx.parent / 'classes.dex'
    with zipfile.ZipFile(jar) as archive:
        expected_dex = archive.read('classes.dex')
    assert cached_jar.read_bytes() == original and dex.read_bytes() == expected_dex
    idx.write_bytes(idx.read_bytes()[:150])
    run_child()
    assert marks(folder).count('built') == 2 and idx.stat().st_size > 150
    print('Truncated index rebuilt from original JAR')
    dex.write_bytes(bytes(len(expected_dex))); run_child()
    assert dex.read_bytes() == expected_dex
    dex.unlink(); cached_jar.unlink(); run_child()
    assert dex.read_bytes() == expected_dex and cached_jar.read_bytes() == original
    print('Hashed package folder, standalone DEX, damaged/missing files restored')

    with engine(args.dll, folder) as e:
        lib = ctypes.CDLL(str(args.dll))
        lib.tvbox_set_cache_dir.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.tvbox_get_cache_dir.argtypes = [ctypes.c_void_p]
        lib.tvbox_get_cache_dir.restype = ctypes.c_char_p
        def current():
            return Path(lib.tvbox_get_cache_dir(e.handle).decode())
        custom = folder / '自定义缓存'
        assert lib.tvbox_set_cache_dir(e.handle, str(custom).encode()) == 0 and current() == custom
        load(e, jar, [site()])
        assert (custom / digest / 'classes.dex').read_bytes() == expected_dex
        assert lib.tvbox_set_cache_dir(e.handle, str(jar).encode()) != 0 and current() == custom
        assert lib.tvbox_set_cache_dir(e.handle, None) == 0
        if os.name == 'nt':
            assert current() == Path(os.environ['LOCALAPPDATA']) / 'TVboxCore'
    print('Public UTF-8 cache path setter/getter, invalid path and reset passed')

    # Independent host handles share read-only DEX metadata, even on different calling threads.
    with contextlib.ExitStack() as stack:
        handles = [stack.enter_context(engine(args.dll, folder)) for _ in range(8)]
        barrier = threading.Barrier(len(handles))
        def load_in_parallel(e):
            barrier.wait(timeout=10)
            load(e, jar, [site()]); search(e, 'probe')
        with concurrent.futures.ThreadPoolExecutor(len(handles)) as pool:
            list(pool.map(load_in_parallel, handles))
    print('Eight simultaneous engine handles: independent results, shared parsed metadata')

    with engine(args.dll, folder) as e:
        load(e, jar, [site('old')]); search(e, 'old')
        jar.write_bytes(variant(original))
        load(e, jar, [site('new')]); search(e, 'new'); search(e, 'old')
        assert len(list(folder.glob('*/index-v2.idx'))) == 2
        override = folder/'override.jar'
        override.write_bytes(original)
        load(e, jar, [site('global'), site('override', jar=str(override))]); search(e,'global'); search(e,'override')
    print('Same filename changes identity, old instance remains usable, per-site override works')

    jar.write_bytes(original)
    sidecar = folder/'payload-dex'/(hashlib.sha256(original).hexdigest()+'.jar')
    sidecar.parent.mkdir(); sidecar.write_bytes(original); run_child()
    sidecar.write_bytes(variant(original)); run_child()
    assert len(list(folder.glob('*/index-v2*.idx'))) == 4
    print('Sidecar creation and replacement each select a different index')

    class Server(BaseHTTPRequestHandler):
        content = original
        requests = []

        def log_message(self, *_): pass

        def do_GET(self):
            data = type(self).content
            etag = '"' + hashlib.sha256(data).hexdigest() + '"'
            code = 304 if self.headers.get('If-None-Match') == etag else 200
            self.requests.append(code)
            self.send_response(code); self.send_header('ETag', etag); self.end_headers()
            if code == 200: self.wfile.write(data)

    server = ThreadingHTTPServer(('127.0.0.1', 0), Server)
    server_thread = threading.Thread(target=server.serve_forever, daemon=True); server_thread.start()
    url = f'http://127.0.0.1:{server.server_port}/spider.jar'
    try:
        with engine(args.dll, folder) as e:
            for data in [original, original, variant(original)]:
                Server.content = data
                load(e, url, [site('remote1'), site('remote2')]); search(e, 'remote2')
            assert Server.requests == [200,304,200], Server.requests
            pinned = url+';md5;'+hashlib.md5(Server.content).hexdigest()
            load(e, pinned, [site()]); assert len(Server.requests) == 3
            load(e, url+';md5;'+'0'*32, [site()], ok=False)
            saved_manifest = next((folder/'http').glob('*.jar.json')).read_bytes()
            Server.content = b'<html>error</html>'
            load(e, url, [site()], ok=False)
            assert next((folder/'http').glob('*.jar.json')).read_bytes() == saved_manifest
            assert not list(folder.glob('*.jar.json'))
    finally:
        server.shutdown(); server.server_close(); server_thread.join()
    print('Local HTTP: one check per subscription, ETag 304 and 200 update, MD5 validation, HTML rejected')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path); parser.add_argument('jar', type=Path)
    parser.add_argument('--child', type=Path)
    args = parser.parse_args(); args.dll = args.dll.resolve(strict=True)
    if args.child:
        with engine(args.dll, args.child) as e:
            load(e, args.jar, [site('a'),site('b')]); search(e,'a'); search(e,'b')
    else:
        with tempfile.TemporaryDirectory(prefix='tvbox-jar-index-') as work:
            tests(args, Path(work))


if __name__ == '__main__':
    main()
