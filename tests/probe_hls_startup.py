"""Offline relay regression: repeated VOD manifests, bounded warmup and seek isolation."""
import base64
import collections
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import io
from urllib.error import HTTPError
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import threading
import time
import unittest
from urllib.request import Request, urlopen

from source_playback import PlaybackRelay


class RelayStartupTest(unittest.TestCase):
    def test_proxy_rejects_empty_or_invalid_hls_body(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        url = relay.register(f'http://127.0.0.1:{relay.port}/proxy?do=hls', {})
        for payload in (b'', b'\n', b'#EXTM3Uinvalid\n', b'<html>upstream error</html>'):
            relay.native_response = lambda source, _range="": (200, {'content-type': 'application/vnd.apple.mpegurl'},
                                                      io.BytesIO(payload), source)
            with self.subTest(payload=payload), self.assertRaises(HTTPError) as failure:
                urlopen(url, timeout=3)
            self.assertEqual(failure.exception.code, 502)
            failure.exception.close()

    def test_native_proxy_forwards_bounded_ranges(self):
        calls = []

        class Session:
            def call(self, method, args, _timeout):
                calls.append((method, args[0]))
                selected = args[0].get('Range')
                if selected:
                    first, last = map(int, selected.removeprefix('bytes=').split('-'))
                    data = bytes(range(20))[first:last + 1]
                    return True, {'status': 206, 'mime': 'video/mp4', 'body': base64.b64encode(data),
                                  'headers': {'Content-Range': f'bytes {first}-{last}/20'}}
                return True, {'status': 200, 'mime': 'video/mp4', 'body': base64.b64encode(bytes(range(20))),
                              'headers': {}}

        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.session = Session()
        relay.timeout = 3
        url = relay.register(f'http://127.0.0.1:{relay.port}/proxy?do=media', {})
        for first, last in ((0, 3), (10, 13)):
            header = f'bytes={first}-{last}'
            with urlopen(Request(url, headers={'Range': header}), timeout=3) as response:
                self.assertEqual(response.status, 206)
                self.assertEqual(response.headers['Content-Range'], f'bytes {first}-{last}/20')
                self.assertEqual(response.read(), bytes(range(first, last + 1)))
            self.assertEqual(calls[-1], ('__playback_proxy__', {'do': 'media', 'Range': header}))
        for header in ('bytes=-4', 'bytes=1-3,10-13', 'bytes=4-2', 'bytes=0-67108864'):
            with urlopen(Request(url, headers={'Range': header}), timeout=3) as response:
                self.assertEqual(response.status, 200)
            self.assertEqual(calls[-1], ('__playback_proxy__', {'do': 'media'}))

    def test_dll_media_suffix_range_and_unsatisfied_length(self):
        calls = []

        class Session:
            def call(self, method, args, _timeout):
                calls.append((method, args[0]))
                if args[0].get('Range') == 'bytes=-4':
                    return True, dict(status=206, mime='video/x-matroska', body=base64.b64encode(b'tail'),
                                      headers={'Content-Range': 'bytes 16-19/20'})
                return True, dict(status=416, mime='', body='', headers={'Content-Range': 'bytes */20'})

        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.session = Session()
        relay.timeout = 3
        url = relay.register(f'http://127.0.0.1:{relay.port}/proxy?do=__tvbox_media&id=abc', {})
        for method in ('GET', 'HEAD'):
            with urlopen(Request(url, method=method, headers={'Range': 'bytes=-4'}), timeout=3) as response:
                self.assertEqual(response.status, 206)
                self.assertEqual(response.headers['Content-Range'], 'bytes 16-19/20')
                self.assertEqual(response.read(), b'tail' if method == 'GET' else b'')
            self.assertEqual(calls[-1], ('__playback_proxy__', {'do': '__tvbox_media', 'id': 'abc', 'Range': 'bytes=-4'}))
        with self.assertRaises(HTTPError) as failure:
            urlopen(Request(url, headers={'Range': 'bytes=20-30'}), timeout=3)
        with failure.exception as response:
            self.assertEqual(response.code, 416)
            self.assertEqual(response.headers['Content-Range'], 'bytes */20')
            self.assertEqual(response.read(), b'')

    def test_native_open_range_streams_only_verified_chunks(self):
        data = bytes(range(20))
        requests = []
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.NATIVE_RANGE_CHUNK = 4
        relay.timeout = 3

        class Session:
            broken = False

            def call(self, method, args, _timeout):
                first, last = map(int, args[0]['Range'].removeprefix('bytes=').split('-'))
                requests.append((first, last))
                last = min(last, len(data) - 1)
                broken = self.broken and first > 10
                total = len(data) + (broken and self.broken == "size")
                etag = "v2" if broken and self.broken == "etag" else "v1"
                return True, {'status': 206, 'mime': 'video/mp4', 'body': base64.b64encode(data[first:last + 1]),
                              'headers': {'Content-Range': f'bytes {first}-{last}/{total}', 'ETag': etag}}

        relay.session = Session()
        url = relay.register(f'http://127.0.0.1:{relay.port}/proxy?do=media', {})
        with urlopen(Request(url, headers={'Range': 'bytes=10-'}), timeout=3) as response:
            self.assertEqual(response.status, 206)
            self.assertEqual(response.headers['Content-Range'], 'bytes 10-19/20')
            self.assertEqual(response.read(), data[10:])
        self.assertEqual(requests, [(10, 13), (14, 17), (18, 19)])
        requests.clear()
        with urlopen(Request(url, headers={'Range': 'bytes=10-'}, method='HEAD'), timeout=3) as response:
            self.assertEqual(response.headers['Content-Length'], '10')
            self.assertEqual(response.read(), b'')
        self.assertEqual(requests, [])
        requests.clear()
        with urlopen(url, timeout=3) as response:
            self.assertEqual(response.status, 200)
            self.assertIsNone(response.headers.get('Content-Range'))
            self.assertEqual(response.read(), data)
        self.assertEqual(requests, [(0, 3), (4, 7), (8, 11), (12, 15), (16, 19)])
        for mismatch in ('size', 'etag'):
            with self.subTest(mismatch=mismatch):
                requests.clear()
                relay.session.broken = mismatch
                url = relay.register(f'http://127.0.0.1:{relay.port}/proxy?do={mismatch}', {})
                request = Request(url, headers={'Range': 'bytes=10-'})
                with urlopen(request, timeout=3) as response:
                    self.assertEqual(response.read(4), data[10:14])
                    self.assertEqual(response.read(4), b'')
                self.assertEqual(requests, [(10, 13), (14, 17)])
                relay.session.broken = False
                with urlopen(request, timeout=3) as response:
                    self.assertEqual(response.read(), data[10:])
                self.assertEqual(requests[2:], [(14, 17), (18, 19)])

    def test_native_range_cache_coalesces_concurrent_reads_and_stays_bounded(self):
        relay = PlaybackRelay()
        self.addCleanup(relay.close)
        relay.NATIVE_RANGE_CHUNK = 4
        relay.NATIVE_RANGE_CACHE_BYTES = 8
        requests = []
        start_readers = threading.Barrier(2)

        def response(url, interval):
            first, last = map(int, interval.removeprefix('bytes=').split('-'))
            requests.append((url, first, last))
            time.sleep(.05)
            return 206, {'content-range': f'bytes {first}-{last}/20', 'etag': 'v1'}, io.BytesIO(b'x' * 4), url

        relay.native_response = response
        url = f'http://127.0.0.1:{relay.port}/proxy?do=media'

        def read_prefix():
            start_readers.wait(timeout=3)
            with relay.native_open_range(url, 0, False, route='a') as (_, _, first, _, tail):
                with closing(tail):
                    return first.read() + next(tail)

        with ThreadPoolExecutor(2) as pool:
            readers = [pool.submit(read_prefix) for _ in range(2)]
            self.assertEqual([reader.result(timeout=3) for reader in readers], [b'x' * 8] * 2)
        self.assertEqual(requests, [(url, 0, 3), (url, 4, 7)])
        with relay.native_open_range(url, 0, True, route='b'):
            pass
        self.assertEqual(requests.count((url, 0, 3)), 2)
        self.assertEqual(relay.native_range_bytes, 8)
        self.assertNotIn(('a', url, 0, 3), relay.native_ranges)
        relay.close()
        self.assertEqual(relay.native_range_bytes, 0)
        self.assertFalse(relay.native_ranges)

    def test_vod_startup(self):
        calls = collections.Counter()
        class Origin(BaseHTTPRequestHandler):
            def do_GET(self):
                calls[self.path] += 1
                manifest = self.path.endswith('.m3u8')
                data = (b'#EXTM3U\n#EXTINF:2,\na.ts\n#EXTINF:2,\nb.ts\n#EXT-X-ENDLIST\n'
                        if manifest else b'G' * 1000)
                if manifest:
                    time.sleep(.08)
                partial = self.headers.get('Range') == 'bytes=10-'
                self.send_response(206 if partial else 200)
                if partial:
                    self.send_header('Content-Range', 'bytes 10-999/1000')
                    data = data[10:]
                self.send_header('Content-Type', 'application/vnd.apple.mpegurl' if manifest else 'video/mp2t')
                self.send_header('Content-Length', str(len(data)))
                self.end_headers()
                self.wfile.write(data)
            def log_message(self, *_): pass
        origin = ThreadingHTTPServer(('127.0.0.1', 0), Origin)
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        try:
            for workers in (1, 2, 8):
                calls.clear()
                relay = PlaybackRelay(workers=workers)
                try:
                    url = relay.register(f'http://127.0.0.1:{origin.server_port}/v.m3u8', {})
                    relay.warm_entry(url)
                    if workers > 1:
                        self.assertTrue(relay.entry_warmup[1].result(3))
                        for future in relay.prefetched.values():
                            self.assertTrue(future.result(3))
                        self.assertEqual(calls['/a.ts'], 1)
                    else:
                        self.assertIsNone(relay.entry_warmup)
                    with urlopen(url) as first, urlopen(url) as repeat:
                        playlist = first.read()
                        self.assertEqual(playlist, repeat.read())
                    self.assertEqual(calls['/v.m3u8'], 1)
                    self.assertEqual(len(relay.prefetched), min(workers-1, 2))
                    for future in relay.prefetched.values():
                        self.assertTrue(future.result(3))
                    part = playlist.decode().splitlines()[2]
                    with urlopen(part) as response:
                        self.assertEqual(response.read(), b'G' * 1000)
                    self.assertEqual(calls['/a.ts'], 1)
                    with urlopen(Request(part, headers={'Range':'bytes=10-'})) as response:
                        self.assertEqual(response.status, 206)
                        self.assertEqual(len(response.read()), 990)
                    self.assertEqual(calls['/a.ts'], 2)
                finally:
                    relay.close()
        finally:
            origin.shutdown()
            origin.server_close()


if __name__ == '__main__':
    unittest.main()
