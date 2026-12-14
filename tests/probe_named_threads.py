"""Exercise DEX Thread constructors, ThreadLocal casts and lazy Stream and Comparator dispatch."""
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
    opts = parser.parse_args()
    runtime = opts.runtime.resolve(strict=True)
    fixture = Path(__file__).with_name('fixtures') / 'NamedThreadsSpider.smali'
    with tempfile.TemporaryDirectory(prefix='tvbox-named-threads-') as name:
        folder = Path(name)
        dex, jar = folder / 'classes.dex', folder / 'fixture.jar'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
        data, _ = probe(opts.dll.resolve(strict=True), jar, folder / 'cache', 0, spider='NamedThreadsSpider')
        if data != {'calls': 3}:
            raise AssertionError(data)
        print('3 Thread constructors, ThreadLocal cast, Stream short-circuit and Comparator dispatch passed')


if __name__ == '__main__':
    main()
