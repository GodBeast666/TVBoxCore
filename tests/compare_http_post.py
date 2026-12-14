# Run the same DEX fixture through MisaTV SpiderHost and the native DLL.
import argparse
import ctypes
import json
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


class EchoHandler(BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        result = {
            'method': self.command,
            'target': self.path,
            'content_types': self.headers.get_all('Content-Type'),
            'accept_encodings': self.headers.get_all('Accept-Encoding'),
            'probe': self.headers['X-Probe'],
            'body_hex': body.hex(),
        }
        data = json.dumps(result, separators=(',', ':')).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *_args):
        pass


def run_jvm(runtime, jar, url):
    classpath = ';'.join(str(p) for p in sorted(runtime.glob('shims/*.jar')) +
                         sorted(runtime.glob('libs/*.jar')))
    commands = [
        ('json', 'homeContent', [url]),
        ('form', 'categoryContent', [url, 'example', '1', '']),
        ('binary', 'detailContent', [url, 'example']),
        ('uri_crypto', 'searchContent', [url, 'example', '1']),
    ]
    requests = [json.dumps(dict(id=key, className='com.github.catvod.spider.HttpPostSpider',
                                method=method, args=args)) for key, method, args in commands]
    with subprocess.Popen([str(runtime / 'jre/bin/java.exe'), '-Djava.security.manager=allow',
                           '-Dfile.encoding=UTF-8', '-cp', classpath, 'SpiderHost', '--serve',
                           str(jar)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding='utf-8') as process:
        try:
            output, errors = process.communicate('\n'.join([*requests, 'quit', '']), timeout=8)
        except subprocess.TimeoutExpired:
            process.kill()
            output, errors = process.communicate()
    replies = {row['id']: row for row in map(json.loads, output.splitlines())}
    for key, _, _ in commands:
        if key not in replies or not replies[key]['ok'] or not replies[key]['data']:
            raise RuntimeError(f'JVM {key}: {replies.get(key)}\n{errors}')
    return {key: json.loads(replies[key]['data']) for key, _, _ in commands}


def run_native(path, jar, url):
    dll = ctypes.CDLL(str(path))
    handle, string, integer = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int

    def bind(name, result, *args):
        fn = getattr(dll, 'tvbox_' + name)
        fn.restype = result
        fn.argtypes = args
        return fn

    create = bind('create', handle)
    destroy = bind('destroy', None, handle)
    load = bind('load_config', integer, handle, string)
    error = bind('last_error', string, handle)
    home = bind('home_content', string, handle, string, integer)
    category = bind('category_content', string, handle, string, string, string, integer, string)
    detail = bind('detail_content', string, handle, string, string)
    search = bind('search_content_ex', string, handle, string, string, integer, string)
    key = b'post_fixture'
    config = {'spider': str(jar), 'sites': [dict(key=key.decode(), type=3,
                                               api='csp_HttpPostSpider', ext=url)]}
    engine = create()
    if not engine:
        raise RuntimeError('tvbox_create failed')
    try:
        if load(engine, json.dumps(config).encode()) != 0:
            raise RuntimeError(error(engine).decode())
        results = {}
        for name, fn, args in [('json', home, (1,)), ('form', category, (b'example', b'1', 1, b'{}')),
                               ('binary', detail, (b'example',)), ('uri_crypto', search, (b'example', 0, b'1'))]:
            response = fn(engine, key, *args)
            if response is None:
                raise RuntimeError(f'Native {name}: {error(engine).decode()}')
            results[name] = json.loads(response)
        return results
    finally:
        destroy(engine)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('runtime', 'converted_jar', 'dex_jar', 'dll'):
        parser.add_argument(name, type=lambda path: Path(path).resolve(strict=True))
    args = parser.parse_args()
    with ThreadingHTTPServer(('127.0.0.1', 0), EchoHandler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            url = f'http://127.0.0.1:{server.server_port}/echo?q=中文 +%2B#fragment'
            expected = run_jvm(args.runtime, args.converted_jar, url)
            print('JVM:', json.dumps(expected, sort_keys=True), flush=True)
            actual = run_native(args.dll, args.dex_jar, url)
            for result in (expected, actual):
                for key, value in [('json', 'deflate'), ('form', 'identity')]:
                    assert result[key]['accept_encodings'] == [value], result[key]
                # Default codec lists vary by HTTP backend. Both must offer gzip exactly once.
                values = result['binary'].pop('accept_encodings') or []
                assert len(values) == 1 and values[0].split(',').count('gzip') == 1, values
            if actual != expected:
                raise RuntimeError(f'Native mismatch: {actual}')
            print('POST, Accept-Encoding, URI, charset and cipher replay passed')
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
