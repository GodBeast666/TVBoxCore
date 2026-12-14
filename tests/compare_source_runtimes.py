"""Run the launcher backend against an HTTP subscription and local runtime fixtures."""

import argparse
import base64
import hashlib
import json
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit


ROW = {'vod_id': 'movie', 'vod_name': 'Fixture', 'vod_play_from': 'line',
       'vod_play_url': 'Episode$asset.m3u8'}
HOME = {'class': [{'type_id': 'movies', 'type_name': 'Films'}], 'list': [ROW]}
LIST = {'list': [ROW]}
PLAYER = {'parse': 0, 'url': 'https://example.invalid/fixture.m3u8'}
PYTHON = f'''from base.spider import Spider as Base
class Spider(Base):
    def init(self, ext): pass
    def homeContent(self, filter): return {HOME!r}
    def homeVideoContent(self): return {LIST!r}
    def categoryContent(self, tid, pg, filter, extend): return {LIST!r}
    def searchContent(self, wd, quick, pg='1'): return {LIST!r}
    def detailContent(self, ids): return {LIST!r}
    def playerContent(self, flag, id, vipFlags): return {PLAYER!r}
'''
JS = {name: f'function {name}(env) {{ return {json.dumps(value)}; }}'
      for name, value in [('home', HOME), ('category', LIST), ('search', LIST),
                          ('detail', LIST), ('play', PLAYER)]}
PHP = '<?php class Spider {' + ''.join(
    f"public function {method}(...$args) {{ return json_decode('{json.dumps(value)}', true); }}"
    for method, value in [('homeContent', HOME), ('homeVideoContent', LIST), ('categoryContent', LIST),
                          ('searchContent', LIST), ('detailContent', LIST), ('playerContent', PLAYER)]
) + '}'
CAT_CONFIG = 'module.exports = {};'
CAT_ROUTES = {'/config': {'sites': [{'key': 'fixture', 'name': 'Cat fixture', 'api': '/spider/fixture'}]},
              '/spider/fixture/init': {}, '/spider/fixture/home': HOME, '/spider/fixture/homeVod': LIST,
              '/spider/fixture/category': LIST, '/spider/fixture/search': LIST, '/spider/fixture/detail': LIST,
              '/spider/fixture/play': PLAYER}
CAT_JS = 'let server; const routes = ' + json.dumps(CAT_ROUTES) + r''';
module.exports.start = async () => {
  server = globalThis.catServerFactory((req, res) => {
    res.setHeader('Content-Type', 'application/json');
    res.end(JSON.stringify(routes[req.url.split('?')[0]] || {}));
  });
  server.listen(0, '127.0.0.1');
};
module.exports.stop = async () => { if (server) server.close(); };
'''


class Handler(BaseHTTPRequestHandler):
    encoded_config = ''

    def do_GET(self):
        url = urlsplit(self.path)
        if url.path == '/root':
            self.reply({'urls': [{'name': 'runtime fixtures', 'url': './sources'}]})
        elif url.path == '/sources':
            self.reply({'sites': [
                {'key': 'python', 'type': 3, 'api': './fixture.py'},
                {'key': 'js', 'type': 3, 'api': './fixture.js', 'ext': {'js': JS}},
                {'key': 'php', 'type': 3, 'api': './fixture.php'},
                {'key': 'json', 'type': 1, 'api': './json'},
                {'key': 'http', 'type': 4, 'api': './http?client=probe',
                 'ext': 'fixture-config', 'header': {'X-Probe': '1'}},
            ]})
        elif url.path == '/fixture.py':
            self.reply(PYTHON)
        elif url.path == '/fixture.js':
            self.reply('// Functions supplied by ext.js')
        elif url.path == '/fixture.php':
            self.reply(PHP)
        elif url.path == '/cat.js.md5':
            self.reply(hashlib.md5(CAT_JS.encode(), usedforsecurity=False).hexdigest())
        elif url.path == '/cat.config.js.md5':
            self.reply(hashlib.md5(CAT_CONFIG.encode(), usedforsecurity=False).hexdigest())
        elif url.path == '/cat.js':
            self.reply(CAT_JS)
        elif url.path == '/cat.config.js':
            self.reply(CAT_CONFIG)
        elif url.path == '/encoded':
            self.reply(self.encoded_config)
        elif url.path in ('/json', '/http'):
            query = parse_qs(url.query)
            if url.path == '/http' and self.headers.get('X-Probe') == '1':
                assert query.get('client') == ['probe'] and query.get('extend') == ['fixture-config']
                if 't' in query:
                    assert json.loads(base64.b64decode(query['ext'][0])) == {'area': 'example'}
                elif 'play' in query:
                    assert query.get('flag') == ['line']
                    self.reply(PLAYER)
                    return
                elif 'wd' in query:
                    assert query.get('quick') == ['0']
                elif not query.get('ids'):
                    assert query.get('filter') == ['1']
            self.reply(LIST if {'t', 'wd', 'ids'} & query.keys() else HOME)
        else:
            self.send_error(404)

    def reply(self, value):
        data = (value if isinstance(value, str) else json.dumps(value)).encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *_args):
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reports', type=Path)
    args = parser.parse_args()
    analyzer = Path(__file__).with_name('analyze_source.py').resolve()
    python = analyzer.parents[1] / 'analyzer-runtime/xiugou/dist/pyruntime/python.exe'
    fixture = json.dumps({'sites': [{'key': 'encoded', 'api': '/json', 'type': 1}]}).encode()
    encrypt = ('import sys; from Crypto.Cipher import AES; from Crypto.Util.Padding import pad; '
               'key=b"fixture"; iv=b"1234567890123"; '
               'cipher=AES.new(key.ljust(16,b"0"), AES.MODE_CBC, iv.ljust(16,b"0")); '
               'print((b"$#"+key+b"#$"+cipher.encrypt(pad(sys.stdin.buffer.read(),16))+iv).hex())')
    encrypted = subprocess.check_output([str(python), '-c', encrypt], input=fixture).decode().strip()
    Handler.encoded_config = '<pre>' + encrypted + '</pre>'
    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory() as work:
            base = f'http://127.0.0.1:{server.server_port}'
            def invoke(path, *options):
                run = subprocess.run([sys.executable, str(analyzer), base + path, '--json', *options],
                                     cwd=work, stdin=subprocess.DEVNULL, capture_output=True, timeout=180)
                return json.loads(run.stdout)

            cat_sites = invoke('/cat.js.md5', '--list')
            assert cat_sites['exit_code'] == 0, cat_sites
            cat = next(site['key'] for site in cat_sites['channels'] if site['name'] == 'Cat fixture')
            for channel, engine in [('python', 'JVM'), ('js', 'JVM'), ('php', 'JVM'),
                                    ('json', 'DLL'), ('http', 'JVM'), (cat, 'JVM')]:
                result = invoke('/cat.js.md5' if channel == cat else '/root',
                                '--channel', channel, '--extend', '{"area":"example"}',
                                '--out', str(args.reports.resolve() / channel))
                stages = result['report']['阶段']
                assert stages[0][engine]['状态'] == '通过', result
                for method in ('homeContent', 'categoryContent', 'searchContent', 'detailContent', 'playerContent'):
                    item = next((row[engine] for row in stages if row['方法'] == method), None)
                    assert item and item['状态'] == 'JSON', (channel, method, result)
                assert stages[-1][engine]['结果']['地址'], result
                print(channel, result['report'].get('参考运行时', 'TVBoxCore DLL'), result['report_md'], flush=True)
            assert invoke('/json', '--list')['channels'][0]['key'] == 'direct'
            assert invoke('/encoded', '--list')['channels'][0]['key'] == 'encoded'
    finally:
        server.shutdown()
        server.server_close()
        thread.join()


if __name__ == '__main__':
    main()
