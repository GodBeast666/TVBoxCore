"""Compare native DexNative.getSpider with MisaTV's shell-shim."""

import argparse
import ctypes
import hashlib
import json
import tempfile
import zipfile
from pathlib import Path

from compare_spider_parameters import run


CLASS = 'com.github.catvod.spider.GuardProbeGuard'


def build_fixture(runtime, folder):
    java, javac, jar = (runtime / 'jre/bin' / (name + '.exe')
                       for name in ('java', 'javac', 'jar'))
    classes = folder / 'classes'
    classes.mkdir()
    sources = Path(__file__).with_name('fixtures')
    run([javac, '--release', '8', '-cp', runtime / 'shims/stubs.jar', '-d', classes,
         sources / 'GuardProbeGuard.java', sources / 'GuardProbe.java', sources / 'guardCase.java'])

    def dex_for(name, members):
        part = folder / (name + '.jar')
        dex = folder / name
        entries = [item for cls in members
                   for item in ('-C', classes, f'com/github/catvod/spider/{cls}.class')]
        run([jar, 'cf', part, *entries])
        run([java, '-cp', runtime / 'd2j/dx-30.0.2.jar', 'com.android.dx.command.Main',
             '--dex', f'--output={dex}', part])
        return dex

    shell = dex_for('classes.dex', ['GuardProbeGuard', 'ProbeLoader', 'DexNative'])
    payload = dex_for('classes2.dex', ['GuardProbe', 'GuardFailure', 'guardCase'])
    combined, shell_only = (folder / name for name in ('combined.jar', 'shell-only.jar'))
    for path, parts in ((combined, (shell, payload)), (shell_only, (shell,))):
        with zipfile.ZipFile(path, 'w') as archive:
            for part in parts:
                archive.writestr(part.name, part.read_bytes())
    jvm_jar = folder / 'jvm.jar'
    run([java, '-cp', str(runtime / 'd2j/*'), 'com.googlecode.dex2jar.tools.Dex2jarCmd',
         '-o', jvm_jar, combined])
    companion = folder / 'payload.jar'
    with zipfile.ZipFile(companion, 'w') as archive:
        archive.writestr('classes.dex', payload.read_bytes())
        archive.comment = b'embedded DEX fixture'
    embedded = folder / 'embedded.jar'
    guard_encoding = bytes.maketrans(b'\x01\x02\x05\x06', b'\x06\x05\x02\x01')
    with zipfile.ZipFile(embedded, 'w') as archive:
        archive.write(shell, 'classes.dex')
        archive.writestr('assets/fixture.guard', companion.read_bytes().translate(guard_encoding))
    rotated = folder / "embedded-rotated.jar"
    encoding = bytearray((((byte << 1) & 255) | (byte >> 7)) ^ 0x5f for byte in range(256))
    encoding[0x2b], encoding[0xae] = encoding[0xae], encoding[0x2b]
    encoding[0xab], encoding[0xad] = encoding[0xad], encoding[0xab]
    with zipfile.ZipFile(rotated, "w") as archive:
        archive.write(shell, "classes.dex")
        archive.writestr("assets/wexshinidie.guard", companion.read_bytes().translate(bytes(encoding)))
    return combined, shell_only, (embedded, rotated), jvm_jar, companion


def run_jvm(runtime, jar):
    classpath = ';'.join(str(p) for p in [runtime / 'shims/shell-shim.jar',
                         *sorted(runtime.glob('shims/*.jar')), *sorted(runtime.glob('libs/*.jar'))])
    inputs = [dict(id=str(i), className=CLASS, method='homeContent', args=['fixture'])
              for i in range(2)]
    # JVM classpath supplies DexNative. The fixture uses the same class loader for the payload.
    output = run([runtime / 'jre/bin/java.exe', '-Djava.security.manager=allow',
                  '-Dfile.encoding=UTF-8', '-Dtvbox.proxy.port=0',
                  f'-Dtvbox.shellShimClasses={jar}', '-cp', classpath, 'SpiderHost',
                  '--serve', jar], '\n'.join([*map(json.dumps, inputs), 'quit', '']))
    replies = [json.loads(line) for line in output.stdout.splitlines()]
    assert len(replies) == len(inputs) and all(item['ok'] for item in replies), (
        f'JVM replies: {replies!r}\n{output.stdout}\n{output.stderr}')
    return [item['data'] for item in replies]


def run_core(path, combined, shell_only, embedded, companion):
    dll = ctypes.CDLL(str(path))
    handle, text, integer = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int

    def bind(name, result, *params):
        fn = getattr(dll, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, params
        return fn

    create = bind('create', handle)
    load = bind('load_config', integer, handle, text)
    error = bind('last_error', text, handle)
    home = bind('home_content', text, handle, text, integer)
    destroy = bind('destroy', None, handle)

    def load_jar(engine, jar):
        config = dict(spider=str(jar), sites=[dict(key='probe', type=3, api='csp_' + CLASS,
                                                  ext='fixture')])
        return load(engine, json.dumps(config).encode())

    def probe_jar(jar):
        assert load_jar(engine, jar) == 0, error(engine)
        replies = []
        for _ in range(2):
            reply = home(engine, b'probe', 1)
            assert reply is not None, error(engine)
            replies.append(reply.decode())
        return replies

    engine = create()
    assert engine
    try:
        assert load_jar(engine, shell_only) != 0
        assert b'the unpacked Spider DEX is required' in error(engine), error(engine)
        directory = shell_only.parent / 'payload-dex'
        assert not directory.exists()
        results = {jar.name: probe_jar(jar) for jar in embedded}
        assert not directory.exists()
        directory.mkdir(exist_ok=True)
        matched = directory / (hashlib.sha256(shell_only.read_bytes()).hexdigest() + '.jar')
        matched.write_bytes(companion.read_bytes())
        try:
            for jar in (shell_only, combined):
                results[jar.name] = probe_jar(jar)
        finally:
            matched.unlink()
        return results
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path, nargs='+')
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='tvbox-dex-native-') as directory:
        combined, shell, embedded, jvm, companion = build_fixture(runtime, Path(directory))
        expected = run_jvm(runtime, jvm)
        expected_value = 'fixture|1|' + '|'.join(['true'] * 18)
        assert expected == [expected_value] * 2, expected
        for dll in args.dll:
            result = run_core(dll.resolve(strict=True), combined, shell, embedded, companion)
            assert all(replies == expected for replies in result.values()), (result, expected)
            print(f'{dll}: DexNative.getSpider JVM/native comparison passed')


if __name__ == '__main__':
    main()
