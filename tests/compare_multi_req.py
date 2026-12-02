"""Replay SpiderApi.multiReq through MisaTV and TVBoxCore against local HTTP."""

import argparse
import ctypes
import json
import socket
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from compare_spider_parameters import run


class Handler(BaseHTTPRequestHandler):
    def reply(self):
        path = self.path
        if path == '/slow':
            if not self.server.fast_seen.wait(4):
                raise RuntimeError('batch requests did not overlap')
        body = self.rfile.read(int(self.headers.get('Content-Length', '0')))
        replies = {'/fast': b' [true,1] ', '/text': b'  true  ', '/empty': b'',
                   '/invalid-json': b'{not valid JSON', '/http-error': b'{"status":404}'}
        data = replies.get(path)
        if data is None:
            data = json.dumps(dict(path=path, method=self.command, body=body.decode(),
                                   content_type=self.headers.get('Content-Type'),
                                   probe=self.headers.get('X-Probe'))).encode()
        self.send_response(404 if path == '/http-error' else 200)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)
        if path == '/fast':
            self.server.fast_seen.set()

    do_GET = do_POST = reply

    def log_message(self, *_args):
        pass


def run_jvm(runtime, jar, cases):
    classpath = ';'.join(str(p) for p in sorted(runtime.glob('shims/*.jar')) +
                         sorted(runtime.glob('libs/*.jar')))
    requests = [json.dumps(dict(id=key, className='com.github.catvod.spider.MultiReqSpider',
                                method='liveContent', args=['', value])) for key, value in cases.items()]
    jvm = run([runtime / 'jre/bin/java.exe', '-Djava.security.manager=allow',
               '-Dfile.encoding=UTF-8', '-cp', classpath, 'SpiderHost', '--serve', jar],
              '\n'.join([*requests, 'quit', '']))
    replies = {row['id']: row for row in map(json.loads, jvm.stdout.splitlines())}
    results = {}
    for key in cases:
        reply = replies.get(key)
        if not reply or not reply['ok']:
            raise RuntimeError(f'JVM {key}: {reply}\n{jvm.stderr}')
        results[key] = decode(reply['data'])
    return results


def decode(value):
    return json.loads(value) if value else value


def run_native(path, jar, cases):
    dll = ctypes.CDLL(str(path))
    handle, string = ctypes.c_void_p, ctypes.c_char_p

    def bind(name, result, *args):
        fn = getattr(dll, 'tvbox_' + name)
        fn.restype, fn.argtypes = result, args
        return fn

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    load = bind('load_config', ctypes.c_int, handle, string)
    live = bind('live_content', string, handle, string, string)
    last_error = bind('last_error', string, handle)
    engine = create()
    if not engine:
        raise RuntimeError('tvbox_create failed')
    try:
        config = {'spider': str(jar), 'sites': [dict(key='batch', type=3, api='csp_MultiReqSpider')]}
        if load(engine, json.dumps(config).encode()):
            raise RuntimeError(last_error(engine).decode())
        results = {}
        for key, value in cases.items():
            response = live(engine, b'batch', value.encode())
            if response is None:
                raise RuntimeError(last_error(engine).decode())
            results[key] = decode(response.decode('utf-8'))
        return results
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('runtime', 'converted_jar', 'dex_jar', 'dll'):
        parser.add_argument(name, type=lambda path: Path(path).resolve(strict=True))
    args = parser.parse_args()
    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server, socket.socket() as closed:
        closed.bind(('127.0.0.1', 0))
        unavailable = f'http://127.0.0.1:{closed.getsockname()[1]}/unavailable'
        server.fast_seen = threading.Event()
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            base = f'http://127.0.0.1:{server.server_port}'
            batch = [{'url': base + '/slow', 'headers': {'X-Probe': 'batch'}},
                     None, 'skip', {'url': base + '/fast'}, {'url': base + '/text'},
                     {'url': base + '/http-error'}, {'url': base + '/empty'},
                     {'url': base + '/invalid-json'}, {}, {'url': 'invalid-url'}, {'url': unavailable},
                     dict(url=base + '/json', method='post', data={'query': '\u4e2d\u6587+&'}),
                     dict(url=base + '/form', method='POST', postType='FORM', data={'q': 'a +&*~'}),
                     dict(url=base + '/raw', method='POST', data='a+b'),
                     dict(url=base + '/no-data', method='POST'),
                     dict(url=base + '/invalid-form', method='POST', postType='form', data={'q': {}}),
                     dict(url=base + '/invalid-header', headers={'X-Probe': 'keep', 'X-Bad': 'a\r\nb'})]
            cases = {'batch': json.dumps(batch), 'built': base + '/built', 'empty': '[]',
                     'null': 'null', 'skipped': '[false,1,null]'}
            expected = run_jvm(args.runtime, args.converted_jar, cases)
            if not isinstance(expected['batch'][0], dict) or expected['batch'][0]['path'] != '/slow':
                raise RuntimeError('JVM did not complete the overlapping requests in input order')
            print('JVM:', json.dumps(expected, ensure_ascii=True), flush=True)
            server.fast_seen.clear()
            actual = run_native(args.dll, args.dex_jar, cases)
            if actual != expected:
                raise RuntimeError(f'Native mismatch: {actual!r}')
            print(f'{len(cases)} SpiderApi.multiReq cases matched')
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
