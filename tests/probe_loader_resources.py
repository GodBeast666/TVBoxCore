"""Offline regression for resource enumeration and a missing optional DEX dependency."""
from contextlib import closing
from pathlib import Path
import subprocess
import sys
import tempfile
from zipfile import ZipFile

from source_probe_runtime import NativeEngine


def main(runtime, dll):
    fixture = Path(__file__).resolve().parent / 'fixtures/ResourceSpider.smali'
    with tempfile.TemporaryDirectory(dir=dll.parent.parent) as temp:
        work = Path(temp)
        dex, jar = work / 'classes.dex', work / 'fixture.jar'
        subprocess.run([runtime / 'jre/bin/java.exe', '-cp', str(runtime / 'd2j/*'),
                        'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture], check=True, timeout=30)
        with ZipFile(jar, 'w') as archive:
            archive.write(dex, 'classes.dex')
            archive.writestr('assets/test.txt', b'ABC')
        config = {'spider': str(jar), 'sites': [dict(type=3, api='csp_ResourceSpider',
                                                    key='test', name='test', ext='')]}
        with closing(NativeEngine(dll)) as engine:
            ok, error = engine.call('__warm__', [config, None, 4000, str(work / 'cache'), 'error', None, {}])
            if not ok:
                raise AssertionError(error)
            result = engine.call('homeContent', [1])
            if result != (True, '{"list":[]}'):
                raise AssertionError(result)


if __name__ == '__main__':
    main(*(Path(arg).resolve(strict=True) for arg in sys.argv[1:]))
