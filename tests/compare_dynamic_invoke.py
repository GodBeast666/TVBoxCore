"""Compare DEX dynamic calls with MisaTV's SpiderHost on the same fixture."""

import argparse
import base64
import ctypes
import hashlib
import json
import subprocess
import tempfile
import threading
import zipfile
from pathlib import Path

from compare_spider_parameters import run


CLASS = 'com.github.catvod.spider.DynamicSpider'
CALLS = [('first', 'homeContent', []), ('again', 'homeContent', []),
         ('badLink', 'searchContent', ['fixture', '1']),
         ('badLinkAgain', 'searchContent', ['fixture', '1']),
         ('wide', 'liveContent', ['fixture']), ('wrongType', 'homeVideoContent', []),
         ('advanced', 'playerContent', ['fixture', 'advanced']),
         ('views', 'categoryContent', ['fixture', '1', '{}']),
         ('serialized', 'detailContent', ['fixture'])]
ERRORS = {'badLink': 'BootstrapMethodError', 'badLinkAgain': 'BootstrapMethodError',
          'wrongType': 'WrongMethodTypeException'}


def run_jvm(runtime, jar):
    classpath = ';'.join(str(path) for path in sorted(runtime.glob('shims/*.jar')) +
                         sorted(runtime.glob('libs/*.jar')))
    command = [runtime / 'jre/bin/java.exe', '-Djava.security.manager=allow', '-Dfile.encoding=UTF-8',
               '-cp', classpath, 'SpiderHost', '--serve', jar]
    replies = {}
    with tempfile.TemporaryFile(mode='w+', encoding='utf-8') as errors:
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errors,
                              text=True, encoding='utf-8') as process:
            deadline = threading.Timer(20, process.kill)
            deadline.start()
            try:
                # Some fixtures assert bootstrap counters established by the prior call.
                for key, method, params in CALLS:
                    request = dict(id=key, className=CLASS, method=method, args=['', *params])
                    process.stdin.write(json.dumps(request) + '\n')
                    process.stdin.flush()
                    line = process.stdout.readline()
                    if not line:
                        errors.seek(0)
                        raise RuntimeError(f'JVM {key} produced no reply\n{errors.read()}')
                    reply = json.loads(line)
                    if reply['id'] != key:
                        raise RuntimeError(f'Unexpected JVM reply: {reply!r}')
                    replies[key] = reply
                process.communicate('quit\n', timeout=5)
            finally:
                deadline.cancel()
                if process.poll() is None:
                    process.kill()
        errors.seek(0)
        diagnostics = errors.read()
    outputs = {}
    for key, _, _ in CALLS:
        reply = replies.get(key)
        if key in ERRORS and reply and not reply['ok']:
            # SpiderHost unwraps BootstrapMethodError to its cause on first linkage.
            invalid_site = key == 'badLink' and reply['data'].startswith(
                'java.lang.ClassCastException: CallSite bootstrap method failed')
            if ERRORS[key] in reply['data'] or invalid_site:
                outputs[key] = ERRORS[key]
                continue
        if not reply or not reply['ok']:
            raise RuntimeError(f'JVM {key}: {reply}\n{diagnostics}')
        outputs[key] = json.loads(reply['data'])
    return outputs


def run_core(path, jar, jvm_stream):
    library = ctypes.CDLL(str(path))
    handle, string, integer = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int

    def bind(name, result, *args):
        fn = getattr(library, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, args
        return fn

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    option = bind('set_option', integer, handle, string, string)
    load = bind('load_config', integer, handle, string)
    home = bind('home_content', string, handle, string, integer)
    live = bind('live_content', string, handle, string, string)
    player = bind('player_content', string, handle, string, string, string)
    category = bind('category_content', string, handle, string, string, string, integer, string)
    detail = bind('detail_content', string, handle, string, string)
    home_video = bind('home_video_content', string, handle, string)
    search = bind('search_content_ex', string, handle, string, string, integer, string)
    last_error = bind('last_error', string, handle)
    engine = create()
    if not engine:
        raise RuntimeError('tvbox_create failed')
    log = path.with_name(path.stem + '-dynamic-invoke.log')
    log.write_text('', encoding='utf-8')
    try:
        if option(engine, b'log_level', b'debug') or option(engine, b'log_file', str(log).encode()):
            raise RuntimeError('Could not configure Core debug logging')
        config = {'spider': str(jar), 'sites': [dict(key='dynamic', type=3, api='csp_DynamicSpider'),
                                               dict(key='reader', type=3, api='csp_LambdaReaderSpider')]}
        if load(engine, json.dumps(config).encode()) != 0:
            raise RuntimeError(last_error(engine).decode())
        outputs = {}
        for key, method, args in CALLS:
            if method == 'homeContent':
                data = home(engine, b'dynamic', 1)
            elif method == 'liveContent':
                data = live(engine, b'dynamic', args[0].encode())
            elif method == 'playerContent':
                data = player(engine, b'dynamic', args[0].encode(), args[1].encode())
            elif method == 'categoryContent':
                data = category(engine, b'dynamic', b'fixture', b'1', 0, b'{}')
            elif method == 'detailContent':
                data = detail(engine, b'dynamic', b'fixture')
            elif method == 'searchContent':
                data = search(engine, b'dynamic', args[0].encode(), 0, args[1].encode())
            else:
                data = home_video(engine, b'dynamic')
            if key in ERRORS and data is None and ERRORS[key].encode() in last_error(engine):
                outputs[key] = ERRORS[key]
                continue
            if data is None:
                raise RuntimeError(f'{key}: {last_error(engine).decode()}')
            outputs[key] = json.loads(data)
        for origin, stream in [('JVM', jvm_stream), ('Core', outputs['serialized']['stream'])]:
            restored = live(engine, b'reader', stream.encode())
            if restored != b'capture-37-verify':
                raise RuntimeError(f'Core restoring {origin} lambda: {restored!r}, {last_error(engine)!r}')
        truncated = base64.b64encode(base64.b64decode(jvm_stream)[:-1])
        if live(engine, b'reader', truncated) is not None or b'StreamCorruptedException' not in last_error(engine):
            raise RuntimeError('Truncated lambda stream did not report StreamCorruptedException')
        return outputs
    finally:
        option(engine, b'log_file', b'')
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path, nargs='+')
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    fixtures = Path(__file__).resolve().parent / 'fixtures'
    with tempfile.TemporaryDirectory(prefix='tvbox-dynamic-') as temporary:
        folder = Path(temporary)
        dex, jar, converted = (folder / name for name in ('classes.dex', 'dynamic-dex.jar', 'dynamic-jvm.jar'))
        java = runtime / 'jre/bin/java.exe'
        tools = str(runtime / 'd2j/*')
        run([java, '-cp', tools, fixtures / 'AssembleDynamicSpider.java', fixtures / 'DynamicSpider.smali', dex,
             fixtures / 'LambdaReaderSpider.smali', fixtures / 'LookupBase.smali'])
        with zipfile.ZipFile(jar, 'w') as archive:
            archive.writestr(zipfile.ZipInfo('classes.dex'), dex.read_bytes())
        unframed = folder / 'dynamic-unframed.jar'
        run([java, '-cp', tools, 'com.googlecode.dex2jar.tools.Dex2jarCmd', '-o', unframed, jar])
        run([java, '-cp', f'{tools};{unframed}', fixtures / 'AddStackMapFrames.java', unframed, converted])
        print('DEX fixture SHA-256', hashlib.sha256(jar.read_bytes()).hexdigest(), flush=True)
        expected = run_jvm(runtime, converted)
        if expected['wide'] != {'wide': 17, 'bootstrapCalls': 1, 'methodType': True, 'failedLinks': 1}:
            raise RuntimeError(f'Unexpected JVM wide/exception/linkage baseline: {expected}')
        if expected['advanced'] != {
            'mutable': 'old/next/next', 'composed': 'bound-bound-constant/bound-inserted-constant-inserted-constant',
            'var': '4/7/true/4/4', 'input': 'alt', 'lambda': 'alt-alt-constant',
            'marker': True, 'serializable': True, 'volatile': 'next',
        }:
            raise RuntimeError(f'Unexpected JVM advanced baseline: {expected["advanced"]}')
        if expected['views'] != {'view': '4/67305985/1', 'combinators': 'right-next-constant', 'lookup': 34,
                                 'threadResult': 74, 'directView': '7', 'reflection': 32}:
            raise RuntimeError(f'Unexpected JVM views baseline: {expected["views"]}')
        def restored(result):
            return run([java, '-cp', converted, fixtures / 'ReadSerializedLambda.java'], result['stream']).stdout.strip()

        jvm_stream = expected['serialized']['stream']
        expected['serialized'] = restored(expected['serialized'])
        if expected['serialized'] != 'capture-37-verify':
            raise RuntimeError(f'Unexpected JVM serialization baseline: {expected["serialized"]}')
        print('JVM:', json.dumps(expected, sort_keys=True), flush=True)
        for dll in args.dll:
            actual = run_core(dll.resolve(strict=True), jar, jvm_stream)
            actual['serialized'] = restored(actual['serialized'])
            if actual != expected:
                raise RuntimeError(f'{dll}: {actual!r} != JVM {expected!r}')
            print(f'{dll.parent.parent.name}: {len(CALLS)} dynamic-invoke comparisons passed')


if __name__ == '__main__':
    main()
