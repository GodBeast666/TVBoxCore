"""Exercise the real Java worker drain deadline while accept is pending."""
import argparse
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from probe_worker_url_parallel import probe


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('runtime', type=Path)
    cli.add_argument('dll', type=Path)
    cli.add_argument('--child', action='store_true')
    args = cli.parse_args()
    if not args.child:
        subprocess.run([sys.executable, __file__, str(args.runtime), str(args.dll), '--child'], check=True, timeout=15)
        return
    with TemporaryDirectory() as folder:
        work = Path(folder)
        dex = work / 'classes.dex'
        subprocess.run([args.runtime / 'jre/bin/java.exe', '-cp', str(args.runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex,
                        Path(__file__).with_name('fixtures') / 'SocketWorkerProbe.smali'], check=True)
        jar = work / 'worker.jar'
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, dex.name)
        try:
            probe(args.dll.resolve(strict=True), jar, work / 'cache', 0, spider='SocketWorkerProbe')
        except RuntimeError as exc:
            if 'worker did not finish before the host call ended' not in str(exc):
                raise
        log = (work / 'native.log').read_text(encoding='utf8')
        if not any('joining worker at deadline' in line and 'io=1' in line for line in log.splitlines()):
            raise AssertionError('accept did not reach blocking I/O at worker teardown')
        print('PASS real DEX worker joined at deadline while blocked in accept; context destroyed')


if __name__ == '__main__':
    main()
