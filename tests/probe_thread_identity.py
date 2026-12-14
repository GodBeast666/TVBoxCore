"""Verify native Thread.currentThread identity and interruption queries."""

import argparse
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile

from probe_worker_url_parallel import probe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path)
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    fixture = Path(__file__).with_name('fixtures') / 'ThreadIdentitySpider.smali'
    with tempfile.TemporaryDirectory() as work:
        folder = Path(work)
        jar, dex = folder / 'fixture.jar', folder / 'classes.dex'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        outcome, _ = probe(args.dll.resolve(strict=True), jar, folder / 'cache', 12345,
                           spider='ThreadIdentitySpider')
        assert outcome == {'thread_identity': True}, outcome
    print('Main thread identity, live worker identity, and inactive worker state passed')


if __name__ == '__main__':
    main()
