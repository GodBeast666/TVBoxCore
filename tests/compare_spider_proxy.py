"""Compare the native proxy APIs with MisaTV's JSONL and real loopback HTTP paths."""

import argparse
import ctypes as c
from contextlib import contextmanager
import hashlib
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import subprocess
import tempfile
import threading
import zipfile
from pathlib import Path
from urllib.parse import urlencode

from compare_spider_parameters import run


INSTANCE_CASES = [
    ('direct', 'ProxySpider', {'mode': 'direct'}),
    ('inherited', 'LocalProxySpider', {'tag': 'a/b+c'}),
    ('null', 'ProxySpider', {'mode': 'null'}),
    ('empty_params', 'ProxySpider', None),
    ('exception', 'ProxySpider', {'mode': 'fail'}),
    ('invalid_tuple', 'ProxySpider', {'mode': 'invalid'}),
]
PLAYBACK_CASES = {
    'binary': {'do': 'fixture', 'segment': 'part/a+b'},
    'empty_body': {'do': 'fixture', 'segment': 'part/a+b', 'kind': 'empty'},
}


@contextmanager
def playback_cases():
    class Upstream(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path == '/missing':
                self.send_error(404)
                return
            if self.path == '/failure':
                self.send_error(503)
                return
            body = b'\xff\x00\x80B'
            self.send_response(200)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    with ThreadingHTTPServer(('127.0.0.1', 0), Upstream) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        base = f'http://127.0.0.1:{server.server_port}'
        cases = dict(PLAYBACK_CASES)
        cases['upstream_binary'] = {**cases['binary'], 'upstream': base + '/segment'}
        cases['upstream_missing'] = {**cases['binary'], 'upstream': base + '/missing'}
        cases['upstream_failure'] = {**cases['binary'], 'upstream': base + '/failure'}
        try:
            yield cases
        finally:
            server.shutdown()
            thread.join()


def build_fixture(runtime, folder):
    java, javac = (runtime / 'jre/bin' / (name + '.exe') for name in ('java', 'javac'))
    classes = folder / 'classes'
    classes.mkdir()
    fixtures = Path(__file__).with_name('fixtures')
    run([javac, '--release', '8', '-cp', runtime / 'shims/stubs.jar', '-d', classes,
         *(fixtures / (name + '.java') for name in ('Proxy', 'LocalProxySpider', 'ProxySpider'))])
    dex = folder / 'classes.dex'
    run([java, '-cp', runtime / 'd2j/dx-30.0.2.jar', 'com.android.dx.command.Main',
         '--dex', f'--output={dex}', classes])
    jar, converted = folder / 'proxy-dex.jar', folder / 'proxy-jvm.jar'
    with zipfile.ZipFile(jar, 'w') as archive:
        archive.writestr(zipfile.ZipInfo('classes.dex'), dex.read_bytes())
    run([java, '-cp', str(runtime / 'd2j/*'), 'com.googlecode.dex2jar.tools.Dex2jarCmd',
         '-o', converted, jar])
    print('DEX fixture SHA-256', hashlib.sha256(jar.read_bytes()).hexdigest(), flush=True)
    return jar, converted


def run_jvm(runtime, jar, cases):
    # The bridge supplies a parent-loaded crawler Proxy for production jars.
    # The fixture supplies that class itself, so leave the bridge jar off this test classpath.
    classpath = ';'.join(str(p) for p in sorted(runtime.glob('shims/*.jar')) +
                         sorted(runtime.glob('libs/*.jar')) if p.name != 'proxy-bridge.jar')
    command = [runtime / 'jre/bin/java.exe', '-Djava.security.manager=allow',
               '-Dfile.encoding=UTF-8', '-Dtvbox.proxy.port=0', '-cp', classpath,
               'SpiderHost', '--serve', jar]
    with tempfile.TemporaryFile(mode='w+', encoding='utf-8') as errors:
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=errors, text=True, encoding='utf-8') as process:
            deadline = threading.Timer(25, process.kill)
            deadline.start()
            try:
                def request(name, cls, method, args):
                    line = json.dumps(dict(id=name, className='com.github.catvod.spider.' + cls,
                                           method=method, args=['', *args]))
                    process.stdin.write(line + '\n')
                    process.stdin.flush()
                    reply = json.loads(process.stdout.readline())
                    if reply['id'] != name:
                        raise RuntimeError(f'Unexpected JVM reply: {reply}')
                    return reply

                prepared = request('prepare', 'ProxySpider', 'playerContent', ['fixture', 'id'])
                if not prepared['ok']:
                    raise RuntimeError(prepared)
                output = {}
                for name, cls, params in INSTANCE_CASES:
                    reply = request(name, cls, 'proxy', [] if params is None else [json.dumps(params)])
                    if name == 'exception':
                        assert not reply['ok'] and 'IllegalStateException: fixture proxy failure' in reply['data']
                        output[name] = 'exception'
                    elif name == 'invalid_tuple':
                        assert reply['ok'] and json.loads(reply['data']) == ['206']
                        output[name] = 'invalid tuple'
                    else:
                        assert reply['ok'], reply
                        if not reply['data']:
                            output[name] = None
                        else:
                            result = json.loads(reply['data'])
                            output[name] = (result[0], result[1], result[2].encode(),
                                            result[3] if len(result) > 3 else {})
                for name, params in cases.items():
                    connection = http.client.HTTPConnection('127.0.0.1', prepared['pp'], timeout=5)
                    try:
                        connection.request('GET', '/proxy?' + urlencode(params))
                        reply = connection.getresponse()
                        output[name] = (reply.status, reply.getheader('Content-Type'), reply.read(), {})
                    finally:
                        connection.close()
                process.communicate('quit\n', timeout=5)
                return output
            except Exception:
                errors.seek(0)
                print(errors.read())
                raise
            finally:
                deadline.cancel()
                if process.poll() is None:
                    process.kill()


class ProxyResponse(c.Structure):
    _fields_ = [('status', c.c_int), ('mime', c.c_char_p), ('headers', c.c_char_p),
                ('body', c.c_void_p), ('size', c.c_size_t)]


def run_core(dll, jar, cases):
    library = c.CDLL(str(dll))
    handle, string, integer = c.c_void_p, c.c_char_p, c.c_int

    def bind(name, result, *args):
        fn = getattr(library, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, args
        return fn

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    load = bind('load_config', integer, handle, string)
    error = bind('last_error', string, handle)
    play = bind('player_content', string, handle, string, string, string)
    instance = bind('proxy', integer, handle, string, string, c.POINTER(ProxyResponse))
    playback = bind('playback_proxy', integer, handle, string, string, c.POINTER(ProxyResponse))
    engine = create()
    assert engine
    try:
        sites = [dict(key=cls, type=3, api='csp_' + cls) for cls in ('ProxySpider', 'LocalProxySpider')]
        assert load(engine, json.dumps(dict(spider=str(jar), sites=sites)).encode()) == 0, error(engine)
        response = ProxyResponse()

        def call(fn, cls, params, expected_error=None):
            result = fn(engine, cls.encode(), params, c.byref(response))
            if expected_error is not None:
                assert result != 0 and expected_error in error(engine), (result, error(engine))
            else:
                assert result == 0 and not error(engine), (result, error(engine))
            if not response.status:
                assert not any((response.mime, response.headers, response.body, response.size))
                return None
            assert result == 0
            return (response.status, response.mime.decode(), c.string_at(response.body, response.size),
                    json.loads(response.headers))

        output = {}
        for name, cls, params in INSTANCE_CASES:
            payload = json.dumps(params).encode() if params is not None else None
            if name == 'exception':
                call(instance, cls, payload, b'IllegalStateException;: fixture proxy failure')
                output[name] = 'exception'
            elif name == 'invalid_tuple':
                call(instance, cls, payload, b'invalid HTTP status')
                output[name] = 'invalid tuple'
            else:
                output[name] = call(instance, cls, payload)

        payload = json.dumps(PLAYBACK_CASES['binary']).encode()
        assert call(playback, 'ProxySpider', payload) is None
        assert play(engine, b'ProxySpider', b'fixture', b'id') == b'{}', error(engine)
        for name, params in cases.items():
            output[name] = call(playback, 'ProxySpider', json.dumps(params).encode())
        call(instance, 'ProxySpider', b'{"tag":[]}', b'JSON scalars')
        call(instance, 'missing', b'{}', '源不存在'.encode())
        return output
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('runtime', type=Path)
    parser.add_argument('dll', type=Path, nargs='+')
    args = parser.parse_args()
    runtime = args.runtime.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix='tvbox-proxy-') as folder, playback_cases() as cases:
        jar, converted = build_fixture(runtime, Path(folder))
        expected = run_jvm(runtime, converted, cases)
        assert expected['binary'] == (206, 'video/mp4', b'\x00\xff\x80B', {}), expected
        assert expected['upstream_binary'] == (206, 'video/mp4', b'\x00\x80B', {}), expected
        assert expected['upstream_missing'] == (404, 'application/octet-stream', b'', {}), expected
        assert expected['upstream_failure'] == (502, 'application/octet-stream', b'', {}), expected
        assert expected['inherited'][3] == {'X-Probe': 'a/b+c', 'Content-Range': 'bytes 0-2/9'}
        for dll in args.dll:
            actual = run_core(dll.resolve(strict=True), jar, cases)
            if actual != expected:
                raise RuntimeError(f'{dll}: TVBoxCore={actual!r} != JVM={expected!r}')
            print(f'{dll}: {len(expected)} JVM/TVBoxCore proxy comparisons passed')


if __name__ == '__main__':
    main()
