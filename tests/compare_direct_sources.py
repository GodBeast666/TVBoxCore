"""Check direct source loading through the same CLI used by the desktop analyzer."""

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from http.server import ThreadingHTTPServer
from io import BytesIO
from pathlib import Path
from threading import Thread
from zipfile import ZipFile
from uuid import uuid4

from compare_source_runtimes import HOME, JS, LIST, PLAYER, PYTHON, Handler


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('dex_jar', type=Path)
    parser.add_argument('class_jar', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    analyzer = Path(__file__).with_name('analyze_source.py').resolve()
    output = args.output.resolve()
    def jar_revision(data, marker):
        buffer = BytesIO(data)
        with ZipFile(buffer, 'a') as archive:
            archive.comment = marker
        return buffer.getvalue()

    tag = uuid4().hex.encode()
    jar_bytes = jar_revision(args.dex_jar.read_bytes(), tag + b'-a')
    jar_sha = hashlib.sha256(jar_bytes).hexdigest()
    with ZipFile(args.dex_jar) as archive:
        dex_bytes = archive.read('classes.dex')
    js_bytes = '\n'.join(JS.values()).encode()
    xml = ('<?xml version="1.0"?><rss><class><ty id="movies">Films</ty></class>'
           '<list><video><id>movie</id><name>Fixture</name><dl><dd flag="line">'
           'Episode$https://example.invalid/test.m3u8</dd></dl></video></list></rss>')

    class DirectHandler(Handler):
        body = jar_bytes
        etag = '"first"'
        modified = 'Thu, 01 Jan 2026 00:00:00 GMT'
        downloads = dict.fromkeys(('/download', '/no-validation', '/last-modified'), 0)

        def reply_jar(self, path):
            headers = {}
            if path == '/download':
                headers['ETag'] = self.etag
                unchanged = self.headers.get('If-None-Match') == self.etag
            elif path == '/last-modified':
                headers['Last-Modified'] = self.modified
                unchanged = self.headers.get('If-Modified-Since') == self.modified
            else:
                unchanged = False
            self.send_response(304 if unchanged else 200)
            for key, value in headers.items():
                self.send_header(key, value)
            self.send_header('Content-Length', '0' if unchanged else str(len(self.body)))
            self.end_headers()
            if not unchanged:
                self.downloads[path] += 1
                self.wfile.write(self.body)

        def do_GET(self):
            path = self.path.split('?', 1)[0]
            if path == '/redirect':
                self.send_response(302)
                self.send_header('Location', '/download?keep=1&part=%2F')
                self.end_headers()
            elif path == '/jar-subscription':
                self.reply({'spider': './redirect?ticket=full;md5;' + hashlib.md5(
                    jar_bytes, usedforsecurity=False).hexdigest(), 'sites': [
                        {'key': 'contract', 'api': 'csp_ContractSpider', 'type': 3}]})
            elif path == '/nested':
                self.reply({'urls': [{'name': 'Script', 'url': './script'},
                                     {'name': 'Existing subscription', 'url': './sources'}]})
            elif path == '/script':
                self.reply(js_bytes.decode())
            elif path == '/python':
                self.reply(PYTHON)
            elif path == '/xml':
                self.reply(xml)
            elif path == '/drpy2.js':
                self.reply('export default {init: x => { if (!x.includes("rule")) throw Error("no rule"); },'
                           f'home: () => ({json.dumps(HOME)}), homeVod: () => ({json.dumps(LIST)}),'
                           f'category: () => ({json.dumps(LIST)}), search: () => ({json.dumps(LIST)}),'
                           f'detail: () => ({json.dumps(LIST)}), play: () => ({json.dumps(PLAYER)})}};')
            elif path in self.downloads:
                self.reply_jar(path)
            else:
                super().do_GET()

    with ThreadingHTTPServer(('127.0.0.1', 0), DirectHandler) as server, tempfile.TemporaryDirectory() as temp:
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            base = f'http://127.0.0.1:{server.server_port}'
            work = Path(temp)
            cache_root = work / '频道缓存'
            fixtures = {'bare.dex': dex_bytes, 'direct.py': PYTHON.encode(), 'direct.js': js_bytes,
                        'response.json': json.dumps(HOME).encode(), 'response.xml': xml.encode(),
                        'rule.js': b'var rule = {title: "Fixture"};'}
            for name, data in fixtures.items():
                (work / name).write_bytes(data)
            local_jar = work / 'spider.jar'
            local_jar.write_bytes(jar_bytes)
            single_class_jar = work / 'single.jar'
            with ZipFile(args.class_jar) as source, ZipFile(single_class_jar, 'w') as target:
                for name in source.namelist():
                    if not name.endswith('/LegacySearchSpider.class'):
                        target.writestr(name, source.read(name))
            sibling = local_jar.parent / 'payload-dex' / (jar_sha + '.jar')
            sibling.parent.mkdir()
            companion_bytes = jar_revision(jar_bytes, tag + b'-companion')
            sibling.write_bytes(companion_bytes)

            def invoke(source, *options):
                run = subprocess.run([sys.executable, str(analyzer), str(source), '--json',
                                      '--cache-dir', str(cache_root), *options],
                                     cwd=work, capture_output=True, timeout=120)
                assert run.stdout, run.stderr.decode(errors='replace')
                result = json.loads(run.stdout)
                assert run.returncode == result['exit_code'], result
                return result

            def analyze(source, label, *options, key='direct'):
                result = invoke(source, '--channel', key, '--out', str(output / label), *options)
                assert 'report' in result, result
                report = result['report']
                assert json.loads(Path(result['report_json']).read_text(encoding='utf-8')) == report
                print(label, [(row['方法'], row['DLL']['状态'], row['JVM']['状态']) for row in report['阶段']],
                      flush=True)
                return report, Path(result['report_md']).read_text(encoding='utf-8')

            nested = invoke(base + '/nested', '--list')
            assert len(nested['channels']) == 6 and not nested['issues'], nested
            online_cache = None
            redirect = '/redirect?ticket=full'
            for location, label, key in ((base + redirect, 'remote-jar', 'direct'),
                                         (base + '/jar-subscription', 'subscription-jar', 'contract'),
                                         (local_jar, 'local-jar', 'direct'),
                                         ((work / 'bare.dex').as_uri(), 'raw-dex', 'direct'),
                                         (single_class_jar, 'class-jar', 'direct'),
                                         (args.class_jar.resolve(), 'class-jar-explicit', 'direct')):
                options = ['--class-name', 'com.github.catvod.spider.ContractSpider'] if label == 'class-jar-explicit' else []
                report, markdown = analyze(location, label, '--keyword', '', *options, key=key)
                metadata = report['载体']
                cached = Path(metadata['本地缓存路径'])
                assert cached.is_absolute() and str(cached) in markdown
                assert cached.parent.parent == cache_root, cached
                assert cached.parent.name == cached.stem == metadata['SHA256'], cached
                assert hashlib.sha256(cached.read_bytes()).hexdigest() == metadata['SHA256']
                assert report['阶段'][0]['JVM']['状态'] == '通过', report
                if not label.startswith('class-jar'):
                    assert report['阶段'][0]['DLL']['状态'] == '通过', report
                if label in ('local-jar', 'remote-jar', 'subscription-jar'):
                    assert (cached.parent / 'classes.dex').read_bytes() == dex_bytes
                    assert list(cached.parent.glob('index-v2*.idx'))
                if label == 'class-jar':
                    assert report['频道']['推断入口类'] == 'com.github.catvod.spider.ContractSpider'
                if label in ('remote-jar', 'subscription-jar'):
                    assert metadata['下载链接'] == base + '/redirect?ticket=full'
                    assert metadata['最终下载链接'] == base + '/download?keep=1&part=%2F'
                    assert metadata['下载链接'] in markdown and metadata['最终下载链接'] in markdown
                if label == 'subscription-jar':
                    assert metadata['声明 MD5 一致']
                    assert metadata['HTTP 状态'] == 304 and cached == online_cache
                if label == 'remote-jar':
                    assert metadata['缓存状态'] == '已下载并缓存'
                    online_cache = cached
                if label == 'raw-dex':
                    assert metadata['原始文件路径'] == str(work / 'bare.dex')
                    assert cached.suffix == '.dex' and cached.read_bytes() == dex_bytes
                if label == 'local-jar':
                    payload = Path(metadata['旁载 DEX 缓存路径'])
                    companion_sha = hashlib.sha256(companion_bytes).hexdigest()
                    assert payload == cache_root / companion_sha / (companion_sha + '.jar'), payload
                    assert payload.read_bytes() == companion_bytes and str(payload) in markdown
            assert DirectHandler.downloads['/download'] == 1, DirectHandler.downloads

            def cached_analysis(path, label, decision, downloads):
                report, _ = analyze(base + path, label, '--native-only', '--keyword', '')
                metadata = report['载体']
                assert metadata['缓存状态'] == decision, metadata
                counter = '/download' if path == redirect else path
                assert DirectHandler.downloads[counter] == downloads, DirectHandler.downloads
                cached = Path(metadata['本地缓存路径'])
                assert cached.read_bytes() == DirectHandler.body, metadata
                return cached

            assert cached_analysis(redirect, 'http-304', '命中缓存（HTTP 304）', 1) == online_cache
            DirectHandler.body = jar_revision(jar_bytes, tag + b'-b')
            DirectHandler.etag = '"second"'
            updated = cached_analysis(redirect, 'http-updated', '已下载并缓存', 2)
            assert updated != online_cache and online_cache.read_bytes() == jar_bytes
            updated.write_bytes(b'damaged cache fixture')
            assert cached_analysis(redirect, 'http-damaged', '已下载并缓存', 3) == updated
            updated.unlink()
            assert cached_analysis(redirect, 'http-missing', '已下载并缓存', 4) == updated
            assert cached_analysis('/no-validation', 'http-no-tag-first', '下载校验一致，复用缓存', 1) == updated
            assert cached_analysis('/no-validation', 'http-no-tag-repeat', '下载校验一致，复用缓存', 2) == updated
            assert cached_analysis('/last-modified', 'http-modified-first', '下载校验一致，复用缓存', 1) == updated
            assert cached_analysis('/last-modified', 'http-modified-304', '命中缓存（HTTP 304）', 1) == updated
            for location, label, options in ((work / 'direct.py', 'local-python', []),
                                              (base + '/python', 'remote-python', []),
                                              (work / 'direct.js', 'local-js', []),
                                              (base + '/script', 'remote-js', []),
                                              (work / 'rule.js', 'drpy', ['--js-engine', base + '/drpy2.js'])):
                report, _ = analyze(location, label, *options)
                assert report['阶段'][0]['JVM']['状态'] == '通过', report
                assert report['阶段'][-1]['JVM']['结果']['地址'], report
            for name in ('response.json', 'response.xml'):
                report, _ = analyze(work / name, name)
                assert report['阶段'][0]['JVM']['结果']['分类数'] == 1, report
                assert report['阶段'][0]['JVM']['结果']['含播放条目数'] == 1, report
            for path in ('/json', '/xml'):
                report, _ = analyze(base + path, 'remote-' + path[1:])
                assert report['阶段'][-1]['DLL']['结果']['地址'], report
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
