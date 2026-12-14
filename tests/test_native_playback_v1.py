"""Offline tests for playback evidence; no accounts, external hosts, or player."""
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
import unittest

from probe_native_playback_v1 import exit_code, media_check, sustained_original
from source_playback import Episode, PlaybackRelay, episode_display_name, episode_list

PAYLOAD = (b'\0\0\0\x18ftyp' + b'x' * 1024) * 49
SEGMENT = (b'\x47' + b'x' * 187) * 5


@contextmanager
def stream(response, path):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            status, headers, data = response(self.path, self.headers.get('Range'))
            self.send_response(status)
            for key, value in headers.items():
                self.send_header(key, value)
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, *_):
            pass

    with ThreadingHTTPServer(('127.0.0.1', 0), Handler) as server:
        worker = Thread(target=server.serve_forever, args=(.05,), daemon=True)
        worker.start()
        relay = PlaybackRelay()
        try:
            yield relay.register(f'http://127.0.0.1:{server.server_port}{path}', {})
        finally:
            relay.close()
            server.shutdown()
            worker.join()


class PlaybackEvidenceTest(unittest.TestCase):
    def file_probe(self, mode):
        offsets = []

        def reply(path, requested):
            self.assertEqual(path, '/test.mp4')
            self.assertIsNotNone(requested)
            offset, end = map(int, requested.removeprefix('bytes=').split('-'))
            offsets.append(offset)
            headers = {'Content-Type': 'video/mp4'}
            if mode == 'ignore' or (mode == 'ignore_later' and offset):
                return 200, headers, PAYLOAD
            if mode == 'wrong_offset' and offset:
                offset, end = offset + 1, end + 1
            total = len(PAYLOAD) + (1 if mode == 'wrong_total' and offset else 0)
            headers['Content-Range'] = f'bytes {offset}-{end}/{total}'
            return 206, headers, PAYLOAD[offset:end + 1]

        with stream(reply, '/test.mp4') as url:
            result = media_check(url, 3)
        self.assertEqual(result['first_read'], 'passed')
        self.assertEqual(offsets, [0] if mode == 'ignore' else [0, len(PAYLOAD) // 2])
        return result['seek']

    def test_episode_size_labels_do_not_modify_spider_values(self):
        raw = '[0.00KB] 样本${"fid":"sample","size":"2147483648"}'
        episode, = episode_list([{'vod_play_url': raw, 'vod_play_from': '夸父原'}])
        self.assertEqual(episode_display_name(episode), '[2.00GB] 样本')
        self.assertEqual((episode.line, episode.name, episode.id), ('夸父原', *raw.split('$', 1)))
        self.assertEqual(episode_display_name(Episode('x', '[0.00KB] 样本', '{"size":true}')), '[大小未知] 样本')
        self.assertEqual(episode_display_name(Episode('x', '[0.00KB] 样本', 'opaque')), '[大小未知] 样本')
        self.assertEqual(episode_display_name(Episode('x', '[4.00GB] 样本', 'opaque')), '[4.00GB] 样本')
        self.assertEqual(episode_display_name(Episode('x', '第1集', 'opaque')), '第1集')
        self.assertEqual(episode_display_name(Episode('x', '样本', 'opaque', 512)), '[512B] 样本')

    def test_file_requires_real_nonzero_range(self):
        for mode, expected in [('good', 'passed_nonzero_range'), ('ignore', 'not_verified_range_ignored'),
                               ('ignore_later', 'failed'), ('wrong_offset', 'failed'), ('wrong_total', 'failed')]:
            with self.subTest(mode=mode):
                self.assertEqual(self.file_probe(mode), expected)

    def test_master_first_and_later_segment(self):
        visited = []

        def reply(path, requested):
            visited.append(path)
            if path == '/master.m3u8':
                return 200, {}, b'#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=10\nvariant.m3u8\n'
            if path == '/variant.m3u8':
                return 200, {}, b'#EXTM3U\n#EXTINF:2,\nfirst.ts\n#EXTINF:2,\nlater.ts\n'
            if path == '/later.ts' and failure:
                return 502, {}, b''
            return 200, {'Content-Type': 'application/octet-stream'}, SEGMENT

        for failure in (False, True):
            with self.subTest(failure=failure):
                visited.clear()
                with stream(reply, '/master.m3u8') as url:
                    result = media_check(url, 3)
                self.assertEqual(visited, ['/master.m3u8', '/variant.m3u8', '/first.ts', '/later.ts'])
                self.assertEqual(result['first_read'], 'passed')
                self.assertEqual(result['seek'], 'failed' if failure else 'passed_later_hls_segment')
                if failure:
                    self.assertEqual((result['stage'], result['http_error']), ('later_segment', 502))

    def test_sustained_range_requires_exact_total_and_full_payload(self):
        offset = len(PAYLOAD) // 2

        def reply(path, requested):
            self.assertEqual(requested, f'bytes={offset}-{len(PAYLOAD)-1}')
            total = len(PAYLOAD) + (1 if bad_total else 0)
            return 206, {'Content-Range': f'bytes {offset}-{len(PAYLOAD)-1}/{total}',
                         'Content-Type': 'video/mp4'}, PAYLOAD[offset:]

        for bad_total in (False, True):
            with stream(reply, '/test.mp4') as url:
                result = sustained_original(url, len(PAYLOAD), 1)
                self.assertEqual(result['outcome'], 'invalid_response' if bad_total else 'ok')
                self.assertEqual(result['bytes'], 0 if bad_total else len(PAYLOAD) - offset)
                self.assertEqual(sustained_original(url, len(PAYLOAD), 1, timeout_seconds=0)['outcome'],
                                 'time_budget_exhausted')

    def test_exit_status_requires_all_native_stages(self):
        passed = dict(mode='native', address='passed', first_read='passed', seek='passed_nonzero_range')
        self.assertEqual(exit_code(passed), 0)
        for key in ('address', 'first_read', 'seek'):
            self.assertEqual(exit_code({**passed, key: 'failed'}), 1)
        self.assertEqual(exit_code({'mode': 'read_only', 'authenticated_read': 'passed'}), 0)
        self.assertEqual(exit_code({'mode': 'read_only', 'authenticated_read': 'failed'}), 1)
        self.assertEqual(exit_code({**passed, 'sustained': {'outcome': 'not_executed'}}), 1)
        self.assertEqual(exit_code({**passed, 'sustained': {'outcome': 'ok'}}), 0)
        self.assertEqual(exit_code({'mode': 'quark-managed-read', 'authenticated_read': 'passed'}), 1)


if __name__ == '__main__':
    unittest.main()
