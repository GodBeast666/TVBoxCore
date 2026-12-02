"""Exercise strict CMS JSON and XML endpoints through the channel analyzer."""

import argparse
import json
import subprocess
import sys
import tempfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread
from urllib.parse import parse_qs, urlsplit


class CmsFixture(BaseHTTPRequestHandler):
    def do_GET(self):
        request = urlsplit(self.path)
        source_type = int(request.path.rsplit('/', 1)[-1])
        query = parse_qs(request.query)
        action = 'videolist' if source_type == 0 else 'detail'
        if any(key in query for key in ('t', 'wd', 'ids')):
            valid = query.get('ac') == [action] and query.get('client') == ['desktop']
            if 't' in query or 'wd' in query:
                valid = valid and query.get('pg') == ['2']
            if not valid:
                self.send_error(422, 'Unexpected CMS query')
                return
        item = dict(vod_id='7', vod_name='Fixture', vod_play_from='test',
                    vod_play_url='Episode$https://example.invalid/test.m3u8')
        if source_type == 0:
            body = ('<rss><list page="2" pagecount="3" recordcount="1"><video>'
                    '<id>7</id><name>Fixture</name><dl><dd flag="test">'
                    'Episode$https://example.invalid/test.m3u8</dd></dl></video></list>'
                    '<class><ty id="1">Films</ty></class></rss>')
        else:
            body = json.dumps({'class': [{'type_id': '1', 'type_name': 'Films'}],
                               'list': [item], 'page': 2, 'pagecount': 3, 'total': 1})
        data = body.encode()
        self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def log_message(self, *_):
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dll', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    dll = args.dll.resolve(strict=True)
    analyzer = Path(__file__).with_name('analyze_source.py')
    server = ThreadingHTTPServer(('127.0.0.1', 0), CmsFixture)
    thread = Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory(prefix='tvbox-cms-') as directory:
            config = Path(directory) / 'sources.json'
            sites = [dict(key=f'cms-{kind}', type=kind,
                          api=f'http://127.0.0.1:{server.server_port}/{kind}?client=desktop&%61c=list')
                     for kind in (0, 1, 4)]
            config.write_text(json.dumps({'sites': sites}), encoding='utf-8')
            success = True
            for site in sites:
                output = args.output / site['key']
                run = subprocess.run([sys.executable, str(analyzer), str(config), '--channel', site['key'],
                                      '--dll', str(dll), '--page', '2', '--native-only', '--json',
                                      '--out', str(output)], capture_output=True, encoding='utf-8', timeout=25)
                report = json.loads((output / 'report.json').read_text(encoding='utf-8'))
                statuses = {stage['方法']: stage['DLL']['状态'] for stage in report['阶段']}
                print(site['key'], statuses, flush=True)
                expected = {'homeContent', 'categoryContent', 'searchContent', 'detailContent', 'playerContent'}
                success &= run.returncode == 0 and all(statuses.get(method) == 'JSON' for method in expected)
            return int(not success)
    finally:
        server.shutdown()
        thread.join()
        server.server_close()


if __name__ == '__main__':
    raise SystemExit(main())
