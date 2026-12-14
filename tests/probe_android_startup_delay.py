"""Check a short Android init delay, while retaining the long-worker bound."""

import argparse
from pathlib import Path
import subprocess
import tempfile
from time import perf_counter
from zipfile import ZipFile

from probe_worker_url_parallel import probe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    dll = args.dll.resolve(strict=True)
    fixture = Path(__file__).with_name('fixtures') / 'AndroidStartupDelaySpider.smali'
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work)
        jar, dex = folder / 'fixture.jar', folder / 'classes.dex'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        def run(case):
            return probe(dll, jar, folder / case, 12345,
                         spider='AndroidStartupDelaySpider', suffix='/' + case)
        short, elapsed = run('short')
        assert short == {'ready': True} and 5800 <= elapsed < 9000, (short, elapsed)
        print(f'short worker completed before homeContent: {elapsed:.1f} ms', flush=True)
        start = perf_counter()
        try:
            run('long')
        except RuntimeError as err:
            elapsed = perf_counter() - start
            assert 'Java worker did not finish' in str(err) and elapsed < 8, (err, elapsed)
            print(f'long worker timed out: {elapsed:.3f}s')
        else:
            raise AssertionError('Long Android worker escaped the init drain bound')


if __name__ == '__main__':
    main()
