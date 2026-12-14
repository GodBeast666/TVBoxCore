"""Run a split DEX Spider through MisaTV's dex2jar and TVBoxCore."""

import argparse
import ctypes
import hashlib
import json
import tempfile
import zipfile
from pathlib import Path

from compare_spider_parameters import run


CLASS = 'com.github.catvod.spider.MultiDexSpider'
CASES = {'first': 'one', 'second': 'two'}


def build_fixture(runtime, folder):
    java, javac, jar = (runtime / 'jre/bin' / (name + '.exe')
                       for name in ('java', 'javac', 'jar'))
    classes = folder / 'classes'
    classes.mkdir()
    sources = Path(__file__).parent / 'fixtures'
    run([javac, '--release', '8', '-cp', runtime / 'shims/stubs.jar', '-d', classes,
         sources / 'MultiDexBase.java', sources / 'MultiDexSpider.java'])
    dex = folder / 'fixture-dex.jar'
    with zipfile.ZipFile(dex, 'w') as archive:
        for file, names in [('classes.dex', ('MultiDexBase', 'MultiDexBase$1', 'MultiDexBase$2',
                                            'MultiDexBase$Metadata', 'MultiDexBase$BuildMetadata',
                                            'MultiDexRender', 'MultiDexProblem', 'MultiDexDecoy')),
                            ('classes2.dex', ('MultiDexSpider', 'MultiDexFailure'))]:
            class_jar = folder / (file + '.jar')
            entries = [arg for name in names for arg in ['-C', classes, f'com/github/catvod/spider/{name}.class']]
            run([jar, 'cf', class_jar, *entries])
            run([java, '-cp', runtime / 'd2j/dx-30.0.2.jar', 'com.android.dx.command.Main',
                 '--dex', f'--output={folder / file}', class_jar])
            archive.writestr(zipfile.ZipInfo(file), (folder / file).read_bytes())
    converted = folder / 'fixture-jvm.jar'
    run([java, '-cp', str(runtime / 'd2j/*'), 'com.googlecode.dex2jar.tools.Dex2jarCmd', '-o', converted, dex])
    print('DEX fixture SHA-256', hashlib.sha256(dex.read_bytes()).hexdigest(), flush=True)
    return dex, converted


def run_jvm(runtime, jar):
    classpath = ';'.join(str(path) for path in sorted(runtime.glob('shims/*.jar')) +
                         sorted(runtime.glob('libs/*.jar')))
    requests = [json.dumps(dict(id=key, className=CLASS, method='homeContent', args=[ext]))
                for key, ext in CASES.items()]
    result = run([runtime / 'jre/bin/java.exe', '-Djava.security.manager=allow', '-Dfile.encoding=UTF-8',
                  '-cp', classpath, 'SpiderHost', '--serve', jar], '\n'.join([*requests, 'quit', '']))
    replies = {reply['id']: reply for reply in map(json.loads, result.stdout.splitlines())}
    outputs = {}
    for key in CASES:
        if key not in replies or not replies[key]['ok']:
            raise RuntimeError(f'JVM {key}: {replies.get(key)}\n{result.stderr}')
        outputs[key] = json.loads(replies[key]['data'])
    return outputs


def run_core(dll_path, dex):
    dll = ctypes.CDLL(str(dll_path))
    handle, string = ctypes.c_void_p, ctypes.c_char_p

    def bind(name, result, *args):
        fn = getattr(dll, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, args
        return fn

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    option = bind('set_option', ctypes.c_int, handle, string, string)
    load = bind('load_config', ctypes.c_int, handle, string)
    home = bind('home_content', string, handle, string, ctypes.c_int)
    last_error = bind('last_error', string, handle)
    log = dll_path.with_name(dll_path.stem + '-multi-dex.log')
    log.write_text('', encoding='utf-8')
    engine = create()
    if not engine:
        raise RuntimeError('tvbox_create failed')
    try:
        if option(engine, b'log_level', b'debug') or option(engine, b'log_file', str(log).encode()):
            raise RuntimeError('Could not configure Core debug logging')
        config = {'spider': str(dex), 'sites': [dict(key=key, type=3, api='csp_MultiDexSpider', ext=ext)
                                              for key, ext in CASES.items()]}
        if load(engine, json.dumps(config).encode()) != 0:
            raise RuntimeError(last_error(engine).decode())
        output = {}
        for key in CASES:
            result = home(engine, key.encode(), 1)
            if result is None:
                raise RuntimeError(last_error(engine).decode())
            output[key] = json.loads(result)
    finally:
        option(engine, b'log_file', b'')
        destroy(engine)
    trace = log.read_text(encoding='utf-8')
    if 'classes2.dex 中的 Lcom/github/catvod/spider/MultiDexSpider;' not in trace:
        raise RuntimeError('Debug log is missing the selected Spider DEX entry')
    if 'classes.dex: Lcom/github/catvod/spider/MultiDexBase;->homeContent(Z)Ljava/lang/String;' not in trace:
        raise RuntimeError('Debug log is missing the inherited method DEX entry')
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path, nargs='+')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='tvbox-multi-dex-') as folder:
        dex, converted = build_fixture(args.runtime.resolve(strict=True), Path(folder))
        expected = run_jvm(args.runtime.resolve(strict=True), converted)
        if any(not result[field] for result in expected.values()
               for field in ('annotationValues', 'collectionTypes', 'boxedValues', 'formCodec')):
            raise RuntimeError('JVM fixture did not exercise the expected reflection, boxing and encoding values')
        print('JVM:', json.dumps(expected, sort_keys=True), flush=True)
        for dll in args.dll:
            actual = run_core(dll.resolve(strict=True), dex)
            if any(not result['isolatedLoader'] for result in actual.values()):
                raise RuntimeError(f'{dll.name}: duplicate-loader identity or static isolation failed: {actual!r}')
            comparable_actual = {key: {field: value for field, value in result.items()
                                       if field != 'isolatedLoader'} for key, result in actual.items()}
            comparable_expected = {key: {field: value for field, value in result.items()
                                         if field != 'isolatedLoader'} for key, result in expected.items()}
            if comparable_actual != comparable_expected:
                raise RuntimeError(f'{dll.name}: {comparable_actual!r} != JVM {comparable_expected!r}')
            print(f'{dll.name}: {len(expected)} multi-DEX comparisons passed')


if __name__ == '__main__':
    main()
