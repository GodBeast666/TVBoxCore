"""Offline differential probe for the two ordinary Spider JAR initialization hooks."""
import argparse
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from compare_spider_parameters import run
from source_probe_runtime import NativeEngine
from source_reference import Companion, XIUGOU


PACKAGE = 'package com.github.catvod.spider;\n'
SPIDER = '''public class HookOrder extends com.github.catvod.crawler.Spider {
    static int sequence;
    public String homeContent(boolean filter) { return Integer.toString(sequence); }
}'''


def probe(work, jdk, dx, dll, primary, fallback):
    classes = work / 'classes'
    classes.mkdir(parents=True)
    sources = {'HookOrder': SPIDER}
    for name, digit, behavior in [('Init', 1, primary), ('InitOrigin', 2, fallback)]:
        if behavior is not None:
            tail = 'throw new IllegalStateException("fixture");' if behavior == 'throw' else ''
            sources[name] = f'''public class {name} {{
                public static void init(android.content.Context ctx) {{
                    HookOrder.sequence = HookOrder.sequence * 10 + {digit}; {tail}
                }}
            }}'''
    files = []
    for name, source in sources.items():
        path = work / (name + '.java')
        path.write_text(PACKAGE + source, encoding='ascii')
        files.append(path)
    run([jdk / 'javac.exe', '-Xlint:-options', '--release', '8', '-cp', XIUGOU / 'dist/companion-service.jar',
         '-d', classes, *files])
    jar = work / 'hooks.jar'
    run([jdk / 'java.exe', '-cp', dx, 'com.android.dx.command.Main', '--dex', f'--output={jar}', classes])
    site = dict(siteKey='hooks', api='csp_HookOrder', jar=str(jar))
    jvm = Companion(work, site, 25)
    native = NativeEngine(dll)
    try:
        def sample(session, warm, params):
            ok, _ = session.call('__warm__', warm, 25) if session is jvm else session.call('__warm__', warm)
            if not ok:
                return 'load_failed'
            ok, raw = session.call('homeContent', params, 25) if session is jvm else session.call('homeContent', params)
            if not ok or raw not in ('0', '1', '2', '12'):
                raise AssertionError(('unexpected fixture result', ok, raw))
            return raw
        config = dict(spider=str(jar), sites=[dict(key='hooks', type=3, api=site['api'])])
        return dict(jvm=sample(jvm, [''], ['', True]), native=sample(native,
                    [config, str(work / 'native.log'), 15000, str(work / 'cache'), 'debug', '0'], [True]))
    finally:
        native.option(native.handle, b'log_file', b'')
        native.close()
        jvm.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('jdk_bin', 'dx_jar', 'dll'):
        parser.add_argument(name, type=lambda s: Path(s).resolve(strict=True))
    args = parser.parse_args()
    cases = [(None, None, '0'), ('ok', None, '1'), (None, 'ok', '2'), ('ok', 'ok', '1'),
             ('throw', 'ok', '12'), ('throw', 'throw', 'load_failed')]
    with TemporaryDirectory() as tmp:
        for primary, fallback, expected in cases:
            result = probe(Path(tmp) / f'{primary}-{fallback}', args.jdk_bin, args.dx_jar, args.dll, primary, fallback)
            print(json.dumps(dict(primary=primary, fallback=fallback, **result)), flush=True)
            if result != dict(jvm=expected, native=expected):
                raise AssertionError((primary, fallback, expected, result))


if __name__ == '__main__':
    main()
