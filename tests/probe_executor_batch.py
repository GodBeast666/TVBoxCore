"""Run a native interpreter probe on an offline smali fixture (default: executor batch)."""
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile


def main(runtime: Path, probe: Path, fixture: Path = Path(__file__).parent / 'fixtures/ExecutorBatchProbe.smali') -> None:
    with tempfile.TemporaryDirectory() as tmp:
        dex = Path(tmp) / 'classes.dex'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True)
        jar = Path(tmp) / 'fixture.jar'
        with zipfile.ZipFile(jar, 'w') as archive:
            archive.write(dex, dex.name)
        subprocess.run([probe, jar], check=True, timeout=20)


if __name__ == '__main__':
    main(*map(Path, sys.argv[1:]))
