"""Measure whether an ordinary two-archive Spider observes host startup side effects."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
from tempfile import TemporaryDirectory

from compare_spider_parameters import run
from source_probe_runtime import NativeEngine
from source_reference import Companion, XIUGOU

PACKAGE = 'package com.github.catvod.spider;\n'
API = 'csp_StateReader'
INNER = {
    'StateReader': '''public class StateReader extends com.github.catvod.crawler.Spider {
        public static int marker;
        public static int seenInOrigin = -1;
        private int seenInInit = -1;
        public void init(android.content.Context ctx, String ext) { seenInInit = marker; }
        public String homeContent(boolean filter) {
            return "[" + seenInOrigin + "," + seenInInit + "," + marker + "]";
        }
    }''',
    'InitOrigin': '''public class InitOrigin {
        public static void init(android.content.Context ctx) { StateReader.seenInOrigin = StateReader.marker; }
    }''',
}


def build_archive(folder, sources, jdk, dx, extra_classes=None):
    classes = folder / 'classes'
    classes.mkdir(parents=True)
    cp = [XIUGOU / 'dist/companion-service.jar']
    if extra_classes:
        cp.append(extra_classes)
    paths = []
    for name, source in sources.items():
        path = folder / (name + '.java')
        path.write_text(PACKAGE + source, encoding='ascii')
        paths.append(path)
    import os
    run([jdk / 'javac.exe', '-Xlint:-options', '--release', '8', '-cp', os.pathsep.join(map(str, cp)),
         '-d', classes, *paths])
    jar = folder / 'fixture.jar'
    run([jdk / 'java.exe', '-cp', dx, 'com.android.dx.command.Main', '--dex', f'--output={jar}', classes])
    return jar


def read_native(dll, jar, folder):
    engine = NativeEngine(dll)
    log = folder / 'native.log'
    try:
        cfg = dict(spider=str(jar), sites=[dict(key='state', type=3, api=API)])
        ok, msg = engine.call('__warm__', [cfg, str(log), 15000, str(folder / 'cache'), 'debug', '0'])
        if not ok:
            raise RuntimeError(msg)
        ok, raw = engine.call('homeContent', [True])
        if not ok:
            raise RuntimeError(raw)
        return json.loads(raw)
    finally:
        engine.option(engine.handle, b'log_file', b'')
        engine.close()


def read_jvm(jar, folder):
    companion = Companion(folder, dict(siteKey='state', api=API, jar=str(jar)), 25)
    try:
        for method, args in [('__warm__', ['']), ('homeContent', ['', True])]:
            ok, raw = companion.call(method, args, 25)
            if not ok:
                raise RuntimeError(raw)
        return json.loads(raw)
    finally:
        companion.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('jdk_bin', 'dx_jar', 'dll'):
        parser.add_argument(name, type=lambda s: Path(s).resolve(strict=True))
    args = parser.parse_args()
    with TemporaryDirectory() as temp:
        root = Path(temp)
        inner = build_archive(root / 'inner', INNER, args.jdk_bin, args.dx_jar)
        results = {'inner_sha256': hashlib.sha256(inner.read_bytes()).hexdigest()}
        results['jvm_inner'] = read_jvm(inner, inner.parent)
        results['native_inner'] = read_native(args.dll, inner, inner.parent)
        for label, write in [('private', 'privateValue'), ('shared', 'StateReader.marker')]:
            folder = root / label
            source = '''public class Init {
                private static int privateValue;
                public static void init(android.content.Context ctx) { WRITE = 73; }
            }'''.replace('WRITE', write)
            carrier = build_archive(folder, {'Init': source}, args.jdk_bin, args.dx_jar, inner.parent / 'classes')
            sidecars = folder / 'payload-dex'
            sidecars.mkdir()
            shutil.copyfile(inner, sidecars / (hashlib.sha256(carrier.read_bytes()).hexdigest() + '.jar'))
            results['native_' + label] = read_native(args.dll, carrier, folder)
        print(json.dumps(results), flush=True)
        for key, expected in [('jvm_inner', 0), ('native_inner', 0), ('native_private', 0), ('native_shared', 73)]:
            if results[key] != [expected] * 3:
                raise AssertionError((key, results[key]))


if __name__ == '__main__':
    main()
