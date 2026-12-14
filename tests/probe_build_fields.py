"""Compare reflected Android build fields with sget through the native C API."""
import argparse
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

from probe_worker_url_parallel import probe


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path)
    args = parser.parse_args()
    fixture = Path(__file__).with_name('fixtures') / 'BuildFieldProbe.smali'
    with TemporaryDirectory() as tmp:
        work = Path(tmp)
        dex = work / 'classes.dex'
        subprocess.run([args.runtime / 'jre/bin/java.exe', '-cp', str(args.runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True)
        jar = work / 'fixture.jar'
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, dex.name)
        result, _ = probe(args.dll.resolve(strict=True), jar, work / 'cache', 0, spider='BuildFieldProbe')
        if result is not True:
            raise AssertionError(result)
        print('PASS MANUFACTURER, MODEL, SDK_INT agree with sget; Build.SDK_INT absent')


if __name__ == '__main__':
    main()
