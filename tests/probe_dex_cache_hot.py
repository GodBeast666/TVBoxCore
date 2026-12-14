"""Controlled proof that warm DEX readers do not wait behind the build mutex."""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from source_probe_runtime import NativeEngine


def child(dll, jar, cache):
    engine = NativeEngine(dll)
    try:
        ok, error = engine.call('__warm__', [{'sites': [{'key': 'probe', 'name': 'fixture', 'type': 3,
                             'api': 'csp_Cloud_quark', 'jar': str(jar)}]}, str(cache / 'native.log'),
                             5000, str(cache), 'debug', None])
        assert ok, error
        ok, content = engine.call('homeContent', [1])
        assert ok and isinstance(json.loads(content), dict), content
    finally:
        engine.close()


def run(dll, jar, cache, hold):
    command = [sys.executable, '-B', __file__, str(dll), str(jar), '--child', str(cache)]
    if not hold:
        subprocess.run(command, check=True, timeout=15)
        return
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.CreateMutexW.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_wchar_p]
    kernel.CreateMutexW.restype = ctypes.c_void_p
    for name in ('ReleaseMutex', 'CloseHandle'):
        getattr(kernel, name).argtypes = [ctypes.c_void_p]
    digest = hashlib.sha256(jar.read_bytes()).hexdigest()
    mutex = kernel.CreateMutexW(None, True, 'Local\\TVBoxCore-DexIndex1-' + digest)
    assert mutex and ctypes.get_last_error() != 183, 'unexpected pre-existing test mutex'
    started = time.monotonic()
    try:
        process = subprocess.Popen(command)
        try:
            assert process.wait(timeout=hold) == 0
            bypassed = True
        except subprocess.TimeoutExpired:
            bypassed = False
    finally:
        kernel.ReleaseMutex(mutex)
        kernel.CloseHandle(mutex)
    assert process.wait(timeout=15) == 0
    return {'finished_while_mutex_held': bypassed, 'elapsed_ms': round((time.monotonic() - started) * 1000, 1)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path)
    parser.add_argument('jar', type=Path)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--child', type=Path)
    args = parser.parse_args()
    dll, jar = args.dll.resolve(strict=True), args.jar.resolve(strict=True)
    if args.child:
        return child(dll, jar, args.child)
    with tempfile.TemporaryDirectory(prefix='tvbox-dex-reader-probe-') as tmp:
        cache = Path(tmp)
        run(dll, jar, cache, None)
        result = {}
        if args.baseline:
            result['baseline'] = run(args.baseline.resolve(strict=True), jar, cache, 1.5)
            assert not result['baseline']['finished_while_mutex_held'], result
        result['optimized'] = run(dll, jar, cache, 1.5)
        assert result['optimized']['finished_while_mutex_held'], result
        index, = cache.glob('*/index-v2.idx')
        saved = index.read_bytes()
        index.write_bytes(b'broken')
        run(dll, jar, cache, None)
        assert index.read_bytes() == saved
        result['corrupt_index_rebuilt'] = True
        print(json.dumps(result))


if __name__ == '__main__':
    main()
