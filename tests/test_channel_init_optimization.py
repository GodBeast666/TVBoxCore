"""Offline tests for analyzer JAR cache latency and validation."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
from pathlib import Path
import tempfile
from threading import Thread
import unittest
import zipfile
from unittest.mock import patch

import source_inventory as inventory
from analyze_source import read_evidence


def carrier(label):
    target = BytesIO()
    with zipfile.ZipFile(target, 'w') as archive:
        archive.writestr('test/Marker.class', label)
    return target.getvalue()


class LocalReadTests(unittest.TestCase):
    def test_growth_after_size_check_still_enforces_limit(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / 'carrier'
            path.write_bytes(b'12345')
            previous = path.stat()
            path.write_bytes(b'12345678')
            with patch.object(inventory.os, 'fstat', return_value=previous):
                self.assertEqual(inventory.read_local_file(path, 8), b'12345678')
                with self.assertRaises(ValueError):
                    inventory.read_local_file(path, 7)
            with self.assertRaises(ValueError):
                inventory.read_local_file(path, 7)


class PinnedJarTests(unittest.TestCase):
    def setUp(self):
        original = carrier('pinned-first')
        self.original = original
        self.requests = []
        self.headers = {}
        self.data = original
        fixture = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_GET(self):
                fixture.requests.append(self.headers.get('If-None-Match'))
                tag = '"' + hashlib.sha256(fixture.data).hexdigest() + '"'
                same = self.headers.get('If-None-Match') == tag
                self.send_response(304 if same else 200)
                self.send_header('ETag', tag)
                for key, value in fixture.headers.items():
                    self.send_header(key, value)
                self.end_headers()
                if not same:
                    self.wfile.write(fixture.data)

        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.addCleanup(self.server.server_close)
        self.thread = Thread(target=self.server.serve_forever, kwargs={'poll_interval': .05}, daemon=True)
        self.thread.start()
        self.addCleanup(self.thread.join)
        self.addCleanup(self.server.shutdown)
        self.url = f'http://127.0.0.1:{self.server.server_port}/spider.jar'
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.cache = self.root / 'cache'

    def get(self, index, *, pin=True, enable=True):
        sha = hashlib.md5(self.original, usedforsecurity=False).hexdigest()
        jar = self.url + (';md5;' + sha if pin else '')
        channel = inventory.Channel((), self.url, {'key': 'probe', 'name': 'fixture', 'api': 'csp_Probe', 'type': 3},
                                    jar, '')
        folder = self.root / str(index)
        folder.mkdir()
        metadata = {}
        path, _ = inventory.prepare_jar(channel, '', folder, 5, metadata, self.cache if enable else None)
        return path.read_bytes(), metadata

    def test_one_download_and_one_scan_for_concurrent_channels(self):
        with inventory._INSPECTION_CACHE_LOCK:
            inventory._INSPECTIONS.clear()
        with patch.object(inventory, 'inspect_carrier', wraps=inventory.inspect_carrier) as inspect:
            with ThreadPoolExecutor(8) as pool:
                results = list(pool.map(self.get, range(8)))
            self.assertEqual(inspect.call_count, 1)
        self.assertEqual(self.requests, [None])
        self.assertTrue(all(data == self.original and meta['声明 MD5 一致'] for data, meta in results))
        self.assertEqual(sum('无网络请求' in m['缓存状态'] for _, m in results), 7)

    def test_index_write_denied_still_prepares_carrier(self):
        write = inventory.atomic_cache_write
        def denied(path, data):
            if path.suffix == '.json':
                raise PermissionError('simulated index sharing conflict')
            write(path, data)
        with patch.object(inventory, 'atomic_cache_write', side_effect=denied):
            body, meta = self.get(0, pin=False)
        self.assertEqual(body, self.original)
        self.assertEqual(Path(meta['本地缓存路径']).read_bytes(), self.original)
        self.assertIn('索引未更新', meta['缓存状态'])

    def test_body_cache_write_denied_still_prepares_pinned_carrier(self):
        with patch.object(inventory, 'atomic_cache_write', side_effect=PermissionError('simulated cache conflict')):
            body, meta = self.get(0)
        self.assertEqual(body, self.original)
        self.assertTrue(meta['声明 MD5 一致'])
        self.assertNotIn('本地缓存路径', meta)
        self.assertIn('使用本次下载', meta['缓存状态'])
        self.assertEqual(self.requests, [None])

    def test_pin_mismatch_does_not_replace_verified_cache(self):
        _, row = self.get(0)
        path = Path(row['本地缓存路径'])
        path.write_bytes(b'broken')
        self.data = carrier('wrong')
        _, mismatch = self.get(1)
        self.assertFalse(mismatch['声明 MD5 一致'])
        self.assertEqual(path.read_bytes(), b'broken')
        self.data = self.original
        body, good = self.get(2)
        self.assertEqual(body, self.original)
        self.assertTrue(good['声明 MD5 一致'])
        self.assertEqual(path.read_bytes(), self.original)

    def test_upstream_json_error_is_not_cached_as_a_jar(self):
        self.data = b'{"error":"fixture private upstream message"}'
        with self.assertRaisesRegex(ValueError, 'JSON 错误响应') as raised:
            self.get(0, pin=False)
        self.assertNotIn('private upstream message', str(raised.exception))
        self.assertFalse((self.root / '0' / 'spider.jar').exists())
        self.assertEqual(list(self.cache.rglob('*')), [])
        self.data = self.original
        body, row = self.get(1, pin=False)
        self.assertEqual(body, self.original)
        self.assertEqual(row['HTTP 状态'], 200)
        self.assertEqual(self.requests, [None, None])

    def test_unpinned_revalidates_and_disabled_cache_still_fetches(self):
        self.get(0, pin=False)
        self.get(1, pin=False)
        self.get(2, enable=False)
        self.assertEqual(len(self.requests), 3)
        self.assertIsNotNone(self.requests[1])
        self.assertIsNone(self.requests[2])

    def test_cache_control_no_cache_revalidates_pinned_body(self):
        self.headers['Cache-Control'] = 'no-cache'
        self.get(0)
        _, result = self.get(1)
        self.assertEqual(result['HTTP 状态'], 304)
        self.assertEqual(len(self.requests), 2)


class InitEvidenceTests(unittest.TestCase):
    def test_subphase_and_longest_workers_survive_noisy_log(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / 'native.log'
            lines = [f'Spider warm stage={stage} ok=1 elapsed_ms=1.250'
                     for stage in ('carrier', 'class', 'host_init', 'host_init_origin',
                                   'host_guard', 'host', 'class_init', 'constructor', 'construct', 'init')]
            lines += [f'Java worker drain workers=1 io_wait_intervals=0 forced_stop=0 elapsed_ms={ms}.000'
                      for ms in (10, 20, 30, 100)]
            lines += ['WinHTTP transport error=12002 phase=headers elapsed_ms=100.000',
                      'unrelated query https://example.invalid/secret?token=private']
            log.write_text('\n'.join(lines) + '\n', encoding='utf-8')
            offset, evidence = read_evidence(log, 0)
            self.assertEqual(evidence[:10], lines[:10])
            self.assertEqual(evidence[10:13], lines[13:10:-1])
            self.assertIn(lines[-2], evidence)
            self.assertNotIn('private', '\n'.join(evidence))
            self.assertEqual(read_evidence(log, offset), (offset, []))


if __name__ == '__main__':
    unittest.main()
