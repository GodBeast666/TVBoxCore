"""Verify one JAR startup and isolated mutable state across simultaneous C API handles."""
import argparse
import concurrent.futures
import tempfile
import threading
from pathlib import Path

from compare_spider_parameters import run
from source_probe_runtime import NativeEngine


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path)
    parser.add_argument('runtime', type=Path)
    args = parser.parse_args()
    runtime = args.runtime.resolve()
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        classes = work / 'classes'
        classes.mkdir()
        fixture = Path(__file__).parent / 'fixtures/HostSnapshotSpider.java'
        run([runtime / 'jre/bin/javac.exe', '--release', '8', '-cp', runtime / 'shims/stubs.jar',
             '-d', classes, fixture])
        jar = work / 'snapshot.jar'
        run([runtime / 'jre/bin/java.exe', '-cp', runtime / 'd2j/dx-30.0.2.jar',
             'com.android.dx.command.Main', '--dex', f'--output={jar}', classes])
        log = work / 'startup.log'
        engines = [NativeEngine(args.dll.resolve()) for _ in range(8)]
        barrier = threading.Barrier(len(engines))
        def warm(pair):
            i, engine = pair
            config = dict(spider=str(jar), sites=[dict(key='probe', type=3, api='csp_HostSnapshotSpider', ext=str(i))])
            barrier.wait(timeout=15)
            ok, error = engine.call('__warm__', [config, str(log), 15000, str(work), 'debug'])
            assert ok, error
        try:
            with concurrent.futures.ThreadPoolExecutor(len(engines)) as pool:
                list(pool.map(warm, enumerate(engines)))
            for i, engine in enumerate(engines):
                ok, result = engine.call('searchContent', ['fixture', 0, '1'])
                assert ok and result == f'{i}|{i}', (i, result)
        finally:
            engines[0].option(engines[0].handle, b'log_file', b'')
            for engine in engines:
                engine.close()
        events = log.read_text(encoding='utf-8')
        assert events.count('JAR host prepared') == 1 and events.count('JAR host restored') == 7
        print('PASS: eight concurrent engines, one startup, independent ext, static fields, aliases and array-backed lists')


if __name__ == '__main__':
    main()
