"""Compare a DEX synchronized, access-ordered map fixture against the Java runtime."""

import argparse
import ctypes
import json
from pathlib import Path
import tempfile
import zipfile

from compare_spider_parameters import run

CLASS = 'com.github.catvod.spider.SyncMapProbe'
EXPECTED = {'result': 'bounded and delegated'}


def native_home(dll_path, jar):
    dll = ctypes.CDLL(str(dll_path))
    handle, text = ctypes.c_void_p, ctypes.c_char_p

    def bind(name, result, *params):
        fn = getattr(dll, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, params
        return fn

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    load = bind('load_config', ctypes.c_int, handle, text)
    error = bind('last_error', text, handle)
    home = bind('home_content', text, handle, text, ctypes.c_int)
    engine = create()
    if not engine:
        raise RuntimeError('tvbox_create failed')
    try:
        config = dict(spider=str(jar), sites=[dict(key='probe', type=3, api='csp_' + CLASS)])
        if load(engine, json.dumps(config).encode()) != 0:
            raise RuntimeError(error(engine))
        reply = home(engine, b'probe', 1)
        if reply is None:
            raise RuntimeError(error(engine))
        return json.loads(reply)
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument('dll', type=lambda path: Path(path).resolve(strict=True))
    opts = parser.parse_args()
    java = opts.runtime / 'jre/bin/java.exe'
    tools = str(opts.runtime / 'd2j/*')
    fixture = Path(__file__).with_name('fixtures') / 'synchronized_map'
    with tempfile.TemporaryDirectory(prefix='tvbox-map-diff-') as tmp:
        dex, jar, jvm_jar = (Path(tmp) / n for n in ('classes.dex', 'fixture.jar', 'jvm.jar'))
        run([java, '-cp', tools, 'com.googlecode.d2j.smali.SmaliCmd', '-o', dex, fixture])
        with zipfile.ZipFile(jar, 'w') as archive:
            archive.write(dex, dex.name)
        run([java, '-cp', tools, 'com.googlecode.dex2jar.tools.Dex2jarCmd', '-o', jvm_jar, jar])
        path = ';'.join(map(str, (jvm_jar, opts.runtime / 'shims/*', opts.runtime / 'libs/*')))
        expected = json.loads(run([java, '-cp', path, CLASS]).stdout)
        actual = native_home(opts.dll, jar)
        if expected != EXPECTED or actual != expected:
            raise AssertionError(f'JVM={expected!r}; native={actual!r}')
        print(json.dumps({'jvm': expected, 'native': actual}))


if __name__ == '__main__':
    main()
